#include <pace/dns/resolver.hpp>
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include "dns/configuration.hpp"
#include "dns/wire.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <sstream>
#include <utility>

namespace
{
using namespace std::chrono_literals;

using pace::test::require;

unsigned get16(std::string_view data, std::size_t offset)
{
    return static_cast<unsigned char>(data[offset]) * 256 + static_cast<unsigned char>(data[offset + 1]);
}

void put16(std::string& data, unsigned value)
{
    data += static_cast<char>(value >> 8);
    data += static_cast<char>(value);
}

std::string dns_name(std::string_view name)
{
    std::string result;
    while (!name.empty())
    {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        result += static_cast<char>(label.size());
        result += label;
        if (dot == std::string_view::npos)
        {
            break;
        }
        name.remove_prefix(dot + 1);
    }
    result += '\0';
    return result;
}

std::string make_reply(std::string_view query, std::string& hostname, unsigned& type)
{
    require(query.size() >= 17 && get16(query, 4) == 1, "invalid test DNS question");
    std::size_t offset = 12;
    while (offset < query.size() && query[offset])
    {
        const auto length = static_cast<unsigned char>(query[offset++]);
        require(length <= 63 && length <= query.size() - offset, "invalid test DNS label");
        if (!hostname.empty())
        {
            hostname += '.';
        }
        for (unsigned i = 0; i < length; ++i)
        {
            char c = query[offset++];
            if (c >= 'A' && c <= 'Z')
            {
                c += 'a' - 'A';
            }
            hostname += c;
        }
    }
    require(offset + 5 <= query.size(), "incomplete test DNS question");
    ++offset;
    type = get16(query, offset);
    offset += 4;
    std::string response(query.substr(0, 2));
    put16(
        response,
        hostname == "missing.pace.test"    ? 0x8183
        : hostname == "refused.pace.test"  ? 0x8185
        : hostname == "servfail.pace.test" ? 0x8182
                                           : 0x8180
    );
    put16(response, 1);
    const bool no_answer =
        hostname == "missing.pace.test" || hostname == "refused.pace.test" || hostname == "servfail.pace.test";
    put16(response, no_answer ? 0 : hostname == "alias.pace.test" ? 2 : 1);
    put16(response, hostname == "missing.pace.test" ? 1 : 0);
    put16(response, 0);
    response.append(query.substr(12, offset - 12));
    if (hostname == "missing.pace.test")
    {
        response += dns_name("pace.test");
        put16(response, 6);
        put16(response, 1);
        response.append("\0\0\0\x3c", 4);
        put16(response, 22);
        response.append(21, '\0'); // Two root names and five uint32s; MINIMUM = 1 s.
        response += '\1';
    }
    if (no_answer)
    {
        return response;
    }
    if (hostname == "alias.pace.test")
    {
        response.append("\xc0\x0c", 2);
        put16(response, 5);
        put16(response, 1);
        response.append("\0\0\0\x3c", 4);
        const auto alias = dns_name("address.pace.test");
        put16(response, alias.size());
        response += alias;
        response += alias;
    }
    else
    {
        response.append("\xc0\x0c", 2);
    }
    put16(response, type);
    put16(response, 1);
    response.append("\0\0\0\x3c", 4);
    if (hostname == "malformed.pace.test")
    {
        put16(response, 4);
        response += '\x7f';
        return response;
    }
    if (type == 1)
    {
        put16(response, 4);
        response.append("\xc0\0\x02\x2a", 4);
    }
    else
    {
        put16(response, 16);
        response.append("\x20\x01\x0d\xb8", 4);
        response.append(11, '\0');
        response += '\x2a';
    }
    return response;
}

pace::task<void> nameserver(pace::udp::socket& socket, unsigned& queries)
{
    std::array<char, 4096> buffer{};
    try
    {
        for (;;)
        {
            const auto packet = co_await socket.receive_from(pace::as_writable_bytes(buffer));
            ++queries;
            std::string hostname;
            unsigned type = 0;
            auto reply = make_reply(std::string_view(buffer.data(), packet.size), hostname, type);
            if (hostname == "silent.pace.test")
            {
                continue;
            }
            if (hostname == "tcp.pace.test" || hostname == "tcp2.pace.test")
            {
                // The client must retry a truncated UDP response on the same server over TCP.
                reply[2] = static_cast<char>(0x83);
                reply[6] = 0;
                reply[7] = 0;
                reply.resize(12 + dns_name(hostname).size() + 4);
            }
            co_await socket.send_to(pace::as_bytes(reply), packet.sender);
        }
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

pace::task<void> tcp_nameserver(pace::tcp::listener& listener, unsigned& queries)
{
    auto socket = co_await listener.accept();
    for (unsigned exchange = 0; exchange < 2; ++exchange)
    {
        std::array<char, 2> prefix{};
        for (std::size_t n = 0; n < prefix.size();)
        {
            const auto count = co_await socket.read_some(pace::as_writable_bytes(std::span<char>(prefix).subspan(n)));
            require(count != 0, "truncated TCP DNS prefix");
            n += count;
        }
        std::string query(get16(std::string_view(prefix.data(), prefix.size()), 0), '\0');
        for (std::size_t n = 0; n < query.size();)
        {
            const auto count = co_await socket.read_some(pace::as_writable_bytes(std::span<char>(query).subspan(n)));
            require(count != 0, "truncated TCP DNS question");
            n += count;
        }
        ++queries;
        std::string hostname;
        unsigned type = 0;
        const auto answer = make_reply(query, hostname, type);
        std::string framed;
        put16(framed, answer.size());
        framed += answer;
        co_await socket.write_all(pace::as_bytes(framed));
    }
}

// TCP and UDP have independent allocations/reservations. A UDP ephemeral port
// may be excluded for TCP on Windows. Reserve TCP first, then retain both sockets;
// retry only fixture port collisions/exclusions, never resolver failures.
std::pair<pace::tcp::listener, pace::udp::socket> bind_nameservers(pace::io_context& io)
{
    for (unsigned attempt = 0;; ++attempt)
    {
        pace::tcp::listener tcp(io, {"127.0.0.1", 0});
        try
        {
            pace::udp::socket udp(io, {"127.0.0.1", tcp.local_endpoint().port});
            return {std::move(tcp), std::move(udp)};
        }
        catch (const std::system_error& error)
        {
            bool collision = error.code() == std::errc::address_in_use;
#ifdef _WIN32
            collision = collision
                        || (error.code().category() == std::system_category()
                            && (error.code().value() == WSAEADDRINUSE || error.code().value() == WSAEACCES));
#endif
            if (!collision || attempt == 63)
            {
                throw;
            }
        }
    }
}

pace::dns::options configuration(const pace::udp::socket& socket)
{
    return {.timeout = 150ms, .tries = 1, .servers = "127.0.0.1:" + std::to_string(socket.local_endpoint().port)};
}

bool contains(const pace::dns::result& value, pace::dns::family type, std::string_view address)
{
    for (const auto& item : value.addresses)
    {
        if (item.type == type && item.text == address)
        {
            return true;
        }
    }
    return false;
}

pace::task<void> checks(pace::io_context& io, pace::dns::options options, unsigned& queries, unsigned& tcp_queries)
{
    auto owned = pace::dns::resolve(std::string("address.pace.test"), pace::dns::family::ipv4, options);
    co_await io.yield();
    require(contains(co_await std::move(owned), pace::dns::family::ipv4, "192.0.2.42"), "owned DNS task lifetime");
    require(
        contains(co_await pace::dns::resolve(io, "::1"), pace::dns::family::ipv6, "::1"),
        "one-shot DNS numeric lookup"
    );
    bool missing = false;
    try
    {
        (void)co_await pace::dns::resolve("missing.pace.test", pace::dns::family::ipv4, options);
    }
    catch (const std::system_error& error)
    {
        missing = error.code().category() == pace::dns::error_category();
    }
    require(missing, "one-shot DNS error category");
    pace::dns::resolver resolver(io, options);
    auto ipv4 = co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4);
    require(ipv4.addresses.size() == 1 && contains(ipv4, pace::dns::family::ipv4, "192.0.2.42"), "A answer");
    auto ipv6 = co_await resolver.resolve("address.pace.test", pace::dns::family::ipv6);
    require(ipv6.addresses.size() == 1 && contains(ipv6, pace::dns::family::ipv6, "2001:db8::2a"), "AAAA answer");
    auto both = co_await resolver.resolve("address.pace.test");
    require(
        both.addresses.size() == 2 && contains(both, pace::dns::family::ipv4, "192.0.2.42")
            && contains(both, pace::dns::family::ipv6, "2001:db8::2a"),
        "dual-stack answer"
    );
    auto alias = co_await resolver.resolve("alias.pace.test", pace::dns::family::ipv4);
    require(contains(alias, pace::dns::family::ipv4, "192.0.2.42"), "CNAME answer");
    require(alias.canonical_name == "address.pace.test", "CNAME canonical name");
    auto fallback = co_await resolver.resolve("tcp.pace.test", pace::dns::family::ipv4);
    require(tcp_queries == 1 && contains(fallback, pace::dns::family::ipv4, "192.0.2.42"), "UDP to TCP DNS fallback");
    (void)co_await resolver.query("tcp2.pace.test", pace::dns::record_type::a);
    require(tcp_queries == 2, "second truncated query did not reuse the TCP connection");
    const auto cached = queries;
    auto records = co_await resolver.query("ADDRESS.PACE.TEST.", pace::dns::record_type::a);
    require(records.records.size() == 1 && queries == cached, "cached address shared across APIs");
    const auto before = queries;
    require(contains(co_await resolver.resolve("127.0.0.1"), pace::dns::family::ipv4, "127.0.0.1"), "numeric IPv4");
    require(contains(co_await resolver.resolve("::1"), pace::dns::family::ipv6, "::1"), "numeric IPv6");
    require(queries == before, "numeric lookups generated DNS traffic");
    for (const auto* name :
         {"missing.pace.test", "refused.pace.test", "servfail.pace.test", "malformed.pace.test", "silent.pace.test"})
    {
        bool failed = false;
        try
        {
            (void)co_await resolver.resolve(name, pace::dns::family::ipv4);
        }
        catch (const std::system_error& e)
        {
            failed = e.code().category() == pace::dns::error_category() || e.code() == std::errc::timed_out;
            if (std::string_view(name) == "silent.pace.test")
            {
                require(e.code() == std::errc::timed_out, "silent DNS lookup did not reach deadline");
            }
        }
        require(failed, "malformed/error/timeout DNS answer was accepted");
    }
    auto negative = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await resolver.query("missing.pace.test", pace::dns::record_type::a);
        }
        catch (const std::system_error& e)
        {
            require(e.code() == std::error_code(4, pace::dns::error_category()), "expected NXDOMAIN");
            co_return;
        }
        throw std::runtime_error("missing name unexpectedly resolved");
    };
    auto sent = queries;
    co_await negative();
    require(queries == sent, "negative answer missed the runtime cache");
    co_await io.sleep_for(1010ms);
    co_await negative();
    require(queries == sent + 1, "SOA minimum did not expire the negative answer");
    options.max_ttl = 0s;
    pace::dns::resolver uncached(io, options);
    sent = queries;
    (void)co_await uncached.query("address.pace.test", pace::dns::record_type::a);
    (void)co_await uncached.query("address.pace.test", pace::dns::record_type::a);
    require(queries == sent + 2, "zero cache limit did not bypass the cache");
    // Failed queries leave the resolver reusable.
    require(
        contains(
            co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4),
            pace::dns::family::ipv4,
            "192.0.2.42"
        ),
        "reuse after failure"
    );
    for (std::string name : {std::string{}, std::string("bad name"), std::string("good\0evil", 9)})
    {
        bool rejected = false;
        try
        {
            (void)co_await resolver.resolve(std::move(name));
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "hostname validation");
    }
    io.stop();
}

pace::task<void> pending(pace::task<pace::dns::result> lookup, bool& canceled)
{
    try
    {
        (void)co_await std::move(lookup);
    }
    catch (const std::system_error& error)
    {
        canceled = error.code() == std::errc::operation_canceled;
    }
}

pace::task<void> cancel_lookup(
    pace::io_context& io,
    std::unique_ptr<pace::dns::resolver>& resolver,
    bool& canceled,
    unsigned mode
)
{
    co_await io.yield();
    require(
        contains(co_await resolver->resolve("127.0.0.1"), pace::dns::family::ipv4, "127.0.0.1"),
        "concurrent lookup on the same resolver"
    );
    if (mode == 0)
    {
        resolver->cancel();
    }
    else if (mode == 1)
    {
        resolver.reset();
    }
    else
    {
        io.stop();
        co_return;
    }
    require(canceled && !io.stopped(), "DNS cancel/destruction did not isolate query");
    if (resolver)
    {
        require(
            contains(co_await resolver->resolve("127.0.0.1"), pace::dns::family::ipv4, "127.0.0.1"),
            "reuse after cancel"
        );
    }
    // Let canceled readiness tasks and the detached bounded timer finish.
    co_await io.sleep_for(120ms);
    io.stop();
}

void cancellation(unsigned mode)
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto resolver = std::make_unique<pace::dns::resolver>(io, configuration(server));
    bool canceled = false;
    io.spawn(nameserver(server, queries));
    io.spawn(pending(resolver->resolve("silent.pace.test", pace::dns::family::ipv4), canceled));
    io.spawn(cancel_lookup(io, resolver, canceled, mode));
    io.run();
    require(canceled, "DNS cancellation failed");
}

pace::task<void> expired_owner(pace::io_context& io, pace::task<pace::dns::result> work, bool& canceled)
{
    co_await pending(std::move(work), canceled);
    io.stop();
}

pace::task<void> reentrant_lookup(
    pace::io_context& io,
    std::unique_ptr<pace::dns::resolver>& resolver,
    bool destroy,
    bool& canceled,
    bool& completed
)
{
    try
    {
        (void)co_await resolver->resolve("silent.pace.test", pace::dns::family::ipv4);
    }
    catch (const std::system_error& error)
    {
        canceled = error.code() == std::errc::operation_canceled;
    }
    require(canceled, "reentrant lookup cancellation");
    // cancel() resumes this continuation synchronously. Exercise both deletion
    // of its resolver and replacing the active query before cancel() returns.
    if (destroy)
    {
        resolver.reset();
    }
    else
    {
        require(
            contains(
                co_await resolver->resolve("address.pace.test", pace::dns::family::ipv4),
                pace::dns::family::ipv4,
                "192.0.2.42"
            ),
            "reentrant network lookup after cancel"
        );
    }
    completed = true;
    io.stop();
}

pace::task<void> reentrant_cancel(
    pace::io_context& io,
    std::unique_ptr<pace::dns::resolver>& resolver,
    bool& canceled,
    bool& returned
)
{
    co_await io.yield();
    resolver->cancel();
    require(canceled, "cancel did not resume the lookup");
    returned = true;
}

void reentrant_cancellation(bool destroy)
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto resolver = std::make_unique<pace::dns::resolver>(io, configuration(server));
    bool canceled = false, completed = false, returned = false;
    io.spawn(nameserver(server, queries));
    io.spawn(reentrant_lookup(io, resolver, destroy, canceled, completed));
    io.spawn(reentrant_cancel(io, resolver, canceled, returned));
    io.run();
    require(completed && returned, "reentrant cancellation incomplete");
    if (!destroy)
    {
        require(queries >= 2, "reentrant lookup did not reach network");
    }
}

pace::task<void> stalled_tcp_nameserver(pace::tcp::listener& listener, bool& accepted, bool& closed)
{
    auto socket = co_await listener.accept();
    std::array<char, 4096> buffer{};
    require(co_await socket.read_some(pace::as_writable_bytes(buffer)) != 0, "TCP fallback did not send query");
    accepted = true;
    while (co_await socket.read_some(pace::as_writable_bytes(buffer)))
    {
    }
    closed = true;
}

pace::task<void> cancel_tcp_lookup(
    pace::io_context& io,
    pace::dns::resolver& resolver,
    bool& accepted,
    bool& closed,
    bool& canceled
)
{
    while (!accepted)
    {
        co_await io.sleep_for(1ms);
    }
    resolver.cancel();
    require(canceled, "TCP fallback cancellation");
    const auto deadline = std::chrono::steady_clock::now() + 200ms;
    while (!closed && std::chrono::steady_clock::now() < deadline)
    {
        co_await io.sleep_for(1ms);
    }
    require(closed, "canceled TCP fallback retained its socket");
    // A reused descriptor must not be affected by stale canceled watchers.
    require(
        contains(
            co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4),
            pace::dns::family::ipv4,
            "192.0.2.42"
        ),
        "reuse after canceled TCP fallback"
    );
    io.stop();
}

void tcp_cancellation()
{
    pace::io_context io;
    auto [listener, server] = bind_nameservers(io);
    unsigned queries = 0;
    pace::dns::resolver resolver(io, configuration(server));
    bool accepted = false, closed = false, canceled = false;
    io.spawn(nameserver(server, queries));
    io.spawn(stalled_tcp_nameserver(listener, accepted, closed));
    io.spawn(pending(resolver.resolve("tcp.pace.test", pace::dns::family::ipv4), canceled));
    io.spawn(cancel_tcp_lookup(io, resolver, accepted, closed, canceled));
    io.run();
    require(accepted && closed && canceled, "TCP fallback cancellation incomplete");
}
} // namespace

TEST_CASE("DNS resolves A, AAAA and CNAME answers, falls back to TCP and rejects bad answers")
{
    pace::io_context io;
    auto [tcp_server, server] = bind_nameservers(io);
    unsigned queries = 0, tcp_queries = 0;
    io.spawn(tcp_nameserver(tcp_server, tcp_queries));
    io.spawn(nameserver(server, queries));
    io.spawn(checks(io, configuration(server), queries, tcp_queries));
    io.run();
}

TEST_CASE("DNS lookup is canceled by cancel, resolver destruction or context stop")
{
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        CAPTURE(mode);
        cancellation(mode);
    }
}

TEST_CASE("canceled DNS continuation can start a new lookup on its resolver")
{
    reentrant_cancellation(false);
}

TEST_CASE("canceled DNS continuation can destroy its resolver")
{
    reentrant_cancellation(true);
}

TEST_CASE("canceling a DNS TCP fallback closes its socket and keeps the resolver usable")
{
    tcp_cancellation();
}

TEST_CASE("lazy DNS lookup is canceled when its resolver was destroyed first")
{
    pace::io_context io;
    bool canceled = false;
    pace::task<pace::dns::result> work;
    {
        pace::dns::resolver resolver(io);
        work = resolver.resolve("127.0.0.1");
    }
    io.spawn(expired_owner(io, std::move(work), canceled));
    io.run();
    require(canceled, "lazy destroyed resolver");
}

TEST_CASE("DNS search configuration honors ndots, limits and absolute names")
{
    using namespace pace::dns;
    system_config config;
    std::istringstream input(
        "nameserver ::1\nsearch corp.test lab.test\noptions ndots:2 attempts:4 timeout:3 rotate\n"
    );
    read_resolv_conf(input, config);
    CHECK(config.servers.at(0).address == "::1");
    CHECK(config.attempts == 4);
    CHECK(config.rotate);
    CHECK(config.attempt_timeout == 3s);
    CHECK(candidates("api.us", config) == std::vector<std::string>{"api.us.corp.test", "api.us.lab.test", "api.us"});
    CHECK(candidates("api.us.test", config).front() == "api.us.test");
    CHECK(candidates("api.us.", config) == std::vector<std::string>{"api.us"});
}

TEST_CASE("DNS decodes typed RDATA and bounds each field by RDLENGTH")
{
    using namespace pace::dns;
    auto decode = [](record_type type, std::string rdata)
    {
        auto q = wire::encode("pace.test", type, false);
        auto packet = q.packet.substr(0, q.packet.size() - 11);
        packet[2] = static_cast<char>(0x81);
        packet[7] = 1;
        packet[11] = 0;
        put16(packet, 0xc00c);
        put16(packet, static_cast<unsigned>(type));
        put16(packet, 1);
        packet.append("\0\0\0\x3c", 4);
        put16(packet, rdata.size());
        return wire::decode(packet + rdata).records.at(0);
    };
    CHECK(std::get<std::string>(decode(record_type::ptr, std::string("\xc0\x0c", 2)).data) == "pace.test");
    auto mx = std::get<mail_exchange>(decode(record_type::mx, std::string("\0\x0a\xc0\x0c", 4)).data);
    CHECK(mx.preference == 10);
    CHECK(mx.exchange == "pace.test");
    auto srv = std::get<service_location>(
        decode(record_type::srv, std::string("\0\1\0\2\0\x50", 6) + dns_name("a.test")).data
    );
    CHECK(srv.port == 80);
    CHECK(srv.target == "a.test");
    auto text = std::get<std::vector<std::string>>(decode(record_type::txt, std::string("\x02hi\x01\0", 5)).data);
    CHECK(text == std::vector<std::string>{"hi", std::string(1, '\0')});
    for (auto type : {record_type::svcb, record_type::https})
    {
        auto data = std::string("\0\1\0\0\1\0\3\2h3", 10);
        auto binding = std::get<service_binding>(decode(type, data).data);
        CHECK(binding.priority == 1);
        CHECK(binding.target == ".");
        CHECK(binding.parameters.at(0).value == std::string("\2h3", 3));
        CHECK_THROWS_AS(decode(type, data + data.substr(3)), std::system_error);
    }
    CHECK_THROWS_AS(decode(record_type::a, "abc"), std::system_error);
    CHECK_THROWS_AS(decode(record_type::aaaa, std::string(17, 'a')), std::system_error);
    CHECK_THROWS_AS(decode(record_type::txt, "\x03hi"), std::system_error);
}

TEST_CASE("TCP hostname connect reaches an IPv4-only listener on localhost")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener local(io, {"127.0.0.1", 0});
            auto port = local.local_endpoint().port;
            auto stream = co_await pace::tcp::connect("localhost", port, {.timeout = 2s});
            CHECK(stream.remote_endpoint().port == port);
            auto peer = co_await local.accept();
            CHECK(peer.remote_endpoint().address == "127.0.0.1");
        }
    );
}
