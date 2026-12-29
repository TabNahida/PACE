#include <pace/dns/encrypted.hpp>
#include <pace/dns/resolver.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/on.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#ifdef PACE_HAS_DNS_ENCRYPTED
#include <pace/tls/stream.hpp>
#include "dns_encrypted/profiles.hpp"
#endif
#ifdef PACE_HAS_DOH
#include <pace/http/router.hpp>
#include <pace/http2.hpp>
#include <pace/http3.hpp>
#include "dns_encrypted/bootstrap.hpp"
#ifdef PACE_HAS_HTTP3
#include "http3/native.hpp"
#endif
#endif
#ifdef PACE_HAS_DOQ
#include <pace/quic.hpp>
#include <pace/tls/ticket.hpp>
#endif
#include "dns/configuration.hpp"
#include "dns/happy_eyeballs.hpp"
#include "dns/tcp_pipeline.hpp"
#include "dns/transport.hpp"
#include "dns/wire.hpp"
#include "nameservers.hpp"
#include "support/pace_test.hpp"
#if (defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP3)) || defined(PACE_HAS_DOQ)
#include "quic/driver.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace
{
using namespace std::chrono_literals;

using pace::test::bind_nameservers;
using pace::test::require;

std::string text_of(std::span<const std::byte> bytes)
{
    return std::string(pace::as_string_view(bytes));
}

unsigned get16(std::string_view data, std::size_t offset)
{
    return static_cast<unsigned char>(data[offset]) * 256 + static_cast<unsigned char>(data[offset + 1]);
}

void put16(std::string& data, unsigned value)
{
    data += static_cast<char>(value >> 8);
    data += static_cast<char>(value);
}

std::string response_question(
    std::string_view name,
    pace::dns::record_type type,
    unsigned answers = 0,
    unsigned authorities = 0,
    unsigned additional = 0
)
{
    auto q = pace::dns::wire::encode(name, type, false);
    auto packet = q.packet.substr(0, 6);
    packet[2] = static_cast<char>(0x81);
    put16(packet, answers);
    put16(packet, authorities);
    put16(packet, additional);
    packet.append(q.packet, 12, q.packet.size() - 23);
    return packet;
}

void append_record(
    std::string& packet,
    std::string_view owner,
    unsigned type,
    std::string_view data,
    unsigned klass = 1,
    unsigned ttl_high = 0
)
{
    packet += owner;
    put16(packet, type);
    put16(packet, klass);
    put16(packet, ttl_high);
    put16(packet, 60);
    put16(packet, static_cast<unsigned>(data.size()));
    packet += data;
}

pace::dns::record decode_record(pace::dns::record_type type, std::string_view rdata)
{
    auto packet = response_question("PaCe.Test", type, 1);
    append_record(packet, "\xc0\x0c", static_cast<unsigned>(type), rdata);
    return pace::dns::wire::decode(packet).records.at(0);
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
    const auto answer_type = type == 255 ? 1u : type; // An ANY query receives an A record.
    put16(response, answer_type);
    put16(response, 1);
    response.append("\0\0\0\x3c", 4);
    if (hostname == "malformed.pace.test")
    {
        put16(response, 4);
        response += '\x7f';
        return response;
    }
    if (answer_type == 1)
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
                if (hostname == "tcp2.pace.test")
                {
                    reply[2] = static_cast<char>(0x81);
                    reply.resize(2048); // Ignore the EDNS size; the client's datagram buffer truncates it.
                }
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

pace::dns::resolver_options configuration(const pace::udp::socket& socket, std::chrono::milliseconds timeout = 150ms)
{
    return {.servers = {"127.0.0.1:" + std::to_string(socket.local_endpoint().port)}, .timeout = timeout, .tries = 1};
}

std::optional<pace::dns::resolution> printer_hosts(std::string_view name, pace::dns::family requested)
{
    std::istringstream input("192.0.2.3 printer\n");
    return pace::dns::read_hosts(input, name, requested);
}

bool contains(const pace::dns::resolution& value, pace::dns::family type, std::string_view address)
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

pace::task<void> checks(
    pace::io_context& io,
    pace::dns::resolver_options options,
    unsigned& queries,
    unsigned& tcp_queries
)
{
    auto owned = pace::dns::async_resolve(std::string("address.pace.test"), pace::dns::family::ipv4, options);
    co_await io.yield();
    require(contains(co_await std::move(owned), pace::dns::family::ipv4, "192.0.2.42"), "owned DNS task lifetime");
    require(
        contains(co_await pace::dns::async_resolve(io, "::1"), pace::dns::family::ipv6, "::1"),
        "one-shot DNS numeric lookup"
    );
    bool missing = false;
    try
    {
        (void)co_await pace::dns::async_resolve("missing.pace.test", pace::dns::family::ipv4, options);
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
    constexpr std::pair<const char*, int> errors[] = {
        {"missing.pace.test", 4},
        {"refused.pace.test", 6},
        {"servfail.pace.test", 3},
        {"malformed.pace.test", 10},
    };
    for (const auto& [name, expected] : errors)
    {
        try
        {
            (void)co_await resolver.resolve(name, pace::dns::family::ipv4);
        }
        catch (const std::system_error& e)
        {
            require(
                e.code() == std::error_code(expected, pace::dns::error_category()),
                std::string(name) + " returned an unexpected error: " + e.what()
            );
            continue;
        }
        throw pace::test::failure(std::string(name) + " unexpectedly resolved");
    }
    auto negative = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await resolver.query("missing.pace.test", pace::dns::record_type::a);
        }
        catch (const std::system_error& e)
        {
            require(e.code() == pace::dns::errc::not_found, "expected NXDOMAIN");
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

pace::task<void> pending(pace::task<pace::dns::resolution> lookup, bool& cancelled)
{
    try
    {
        (void)co_await std::move(lookup);
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
}

pace::task<void> cancel_lookup(
    pace::io_context& io,
    std::unique_ptr<pace::dns::resolver>& resolver,
    bool& cancelled,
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
    require(cancelled && !io.stopped(), "DNS cancel/destruction did not isolate query");
    if (resolver)
    {
        require(
            contains(co_await resolver->resolve("127.0.0.1"), pace::dns::family::ipv4, "127.0.0.1"),
            "reuse after cancel"
        );
    }
    // Let cancelled readiness tasks and the detached bounded timer finish.
    co_await io.sleep_for(120ms);
    io.stop();
}

void cancellation(unsigned mode)
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto resolver = std::make_unique<pace::dns::resolver>(io, configuration(server));
    bool cancelled = false;
    io.spawn(nameserver(server, queries));
    io.spawn(pending(resolver->resolve("silent.pace.test", pace::dns::family::ipv4), cancelled));
    io.spawn(cancel_lookup(io, resolver, cancelled, mode));
    io.run();
    require(cancelled, "DNS cancellation failed");
}

pace::task<void> expired_owner(pace::io_context& io, pace::task<pace::dns::resolution> work, bool& cancelled)
{
    co_await pending(std::move(work), cancelled);
    io.stop();
}

pace::task<void> reentrant_lookup(
    pace::io_context& io,
    std::unique_ptr<pace::dns::resolver>& resolver,
    bool destroy,
    bool& cancelled,
    bool& completed
)
{
    try
    {
        (void)co_await resolver->resolve("silent.pace.test", pace::dns::family::ipv4);
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled, "reentrant lookup cancellation");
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
    bool& cancelled,
    bool& returned
)
{
    co_await io.yield();
    resolver->cancel();
    require(cancelled, "cancel did not resume the lookup");
    returned = true;
}

void reentrant_cancellation(bool destroy)
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto resolver = std::make_unique<pace::dns::resolver>(io, configuration(server));
    bool cancelled = false, completed = false, returned = false;
    io.spawn(nameserver(server, queries));
    io.spawn(reentrant_lookup(io, resolver, destroy, cancelled, completed));
    io.spawn(reentrant_cancel(io, resolver, cancelled, returned));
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
    bool& cancelled
)
{
    while (!accepted)
    {
        co_await io.sleep_for(1ms);
    }
    resolver.cancel();
    require(cancelled, "TCP fallback cancellation");
    const auto deadline = std::chrono::steady_clock::now() + 200ms;
    while (!closed && std::chrono::steady_clock::now() < deadline)
    {
        co_await io.sleep_for(1ms);
    }
    require(closed, "cancelled TCP fallback retained its socket");
    // A reused descriptor must not be affected by stale cancelled watchers.
    require(
        contains(
            co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4),
            pace::dns::family::ipv4,
            "192.0.2.42"
        ),
        "reuse after cancelled TCP fallback"
    );
    io.stop();
}

void tcp_cancellation()
{
    pace::io_context io;
    auto [listener, server] = bind_nameservers(io);
    unsigned queries = 0;
    pace::dns::resolver resolver(io, configuration(server));
    bool accepted = false, closed = false, cancelled = false;
    io.spawn(nameserver(server, queries));
    io.spawn(stalled_tcp_nameserver(listener, accepted, closed));
    io.spawn(pending(resolver.resolve("tcp.pace.test", pace::dns::family::ipv4), cancelled));
    io.spawn(cancel_tcp_lookup(io, resolver, accepted, closed, cancelled));
    io.run();
    require(accepted && closed && cancelled, "TCP fallback cancellation incomplete");
}
} // namespace

TEST_CASE("DNS resolves A, AAAA and CNAME answers, falls back to TCP and rejects bad answers")
{
    pace::io_context io;
    auto [tcp_server, server] = bind_nameservers(io);
    unsigned queries = 0, tcp_queries = 0;
    io.spawn(tcp_nameserver(tcp_server, tcp_queries));
    io.spawn(nameserver(server, queries));
    io.spawn(checks(io, configuration(server, 2s), queries, tcp_queries));
    io.run();
}

TEST_CASE("DNS error codes, moved resolvers and the blocking lookup")
{
    using namespace pace::dns;
    const std::error_code code = errc::not_found;
    CHECK(code.category() == error_category());
    CHECK(code.value() == 4);
    CHECK(std::string(error_category().name()) == "pace.dns");
    CHECK(make_error_code(errc::bad_response).value() == 10);

    pace::io_context io;
    resolver first(io);
    resolver second(std::move(first));
    CHECK(&first.context() == &io);
    first.cancel();
    first = std::move(second);
    CHECK(&first.context() == &io);

    const auto local = resolve("127.0.0.1");
    REQUIRE(local.addresses.size() == 1);
    CHECK(local.addresses.front().text == "127.0.0.1");
    CHECK(resolve("localhost", family::ipv6).addresses.front().text == "::1");
    CHECK_THROWS_AS(
        (void)resolve("localhost", family::any, {.timeout = std::chrono::milliseconds(0)}),
        std::invalid_argument
    );
}

TEST_CASE("DNS lookup to a silent server reports deadline expiry")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    pace::dns::resolver resolver(io, configuration(server, 150ms));
    unsigned queries = 0;
    auto client = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await resolver.resolve("silent.pace.test", pace::dns::family::ipv4);
        }
        catch (const std::system_error& e)
        {
            require(e.code() == std::errc::timed_out, e.what());
            io.stop();
            co_return;
        }
        throw pace::test::failure("silent DNS lookup unexpectedly resolved");
    };
    io.spawn(nameserver(server, queries));
    io.spawn(client());
    io.run();
}

TEST_CASE("DNS query sockets skip ports already bound on a specific address")
{
    for (const auto family : {pace::address_family::ipv4, pace::address_family::ipv6})
    {
        pace::io_context io;
        const auto loopback = family == pace::address_family::ipv4 ? "127.0.0.1" : "::1";
        const pace::udp::socket server(io, {loopback, 0, family});
        const auto reserved = server.local_endpoint().port;
        auto query = pace::dns::open_udp_query_socket(io, family, reserved);
        CHECK(query.local_endpoint().port != reserved);
    }
}

TEST_CASE("Concurrent identical questions share a datagram and NXDOMAIN spans record types")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    io.spawn(nameserver(server, queries));
    auto client = [&]() -> pace::task<void>
    {
        pace::dns::resolver resolver(io, configuration(server));
        auto query = [&]() { return resolver.query("address.pace.test.", pace::dns::record_type::a); };
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto first = group.spawn(query());
                auto second = co_await query();
                require(
                    second.records.size() == 1 && (co_await std::move(first)).records.size() == 1,
                    "both subscribers get an answer"
                );
            }
        );
        require(queries == 1, "duplicate concurrent UDP question");
        for (auto type : {pace::dns::record_type::a, pace::dns::record_type::aaaa})
        {
            try
            {
                (void)co_await resolver.query("missing.pace.test.", type);
                throw std::runtime_error("unexpected positive answer");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == pace::dns::errc::not_found, "expected NXDOMAIN");
            }
        }
        require(queries == 2, "NXDOMAIN was not shared across types");
        io.stop();
    };
    io.spawn(client());
    io.run();
}

TEST_CASE("Pipelined TCP fallbacks accept replies in reverse order")
{
    pace::io_context io;
    auto [listener, udp] = bind_nameservers(io);
    unsigned queries = 0;
    io.spawn(nameserver(udp, queries));
    bool idle_closed = false;
    auto server = [&]() -> pace::task<void>
    {
        auto stream = co_await listener.accept();
        std::vector<std::string> replies;
        for (int i = 0; i < 2; ++i)
        {
            auto header = text_of(co_await stream.read_exact(2));
            auto question = text_of(co_await stream.read_exact(get16(header, 0)));
            std::string name;
            unsigned type = 0;
            auto answer = make_reply(question, name, type);
            std::string frame;
            put16(frame, answer.size());
            replies.push_back(frame + answer);
        }
        co_await stream.write_all(pace::as_bytes(replies.back()));
        co_await stream.write_all(pace::as_bytes(replies.front()));
        std::array<char, 1> byte{};
        idle_closed = (co_await stream.read_some(pace::as_writable_bytes(byte))) == 0;
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(udp);
        options.tcp_idle_timeout = 25ms;
        pace::dns::resolver resolver(io, options);
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto first = group.spawn(resolver.query("tcp.pace.test", pace::dns::record_type::a));
                auto second = co_await resolver.query("tcp2.pace.test", pace::dns::record_type::aaaa);
                require(second.canonical_name == "tcp2.pace.test", "AAAA reply delivered to wrong waiter");
                require(
                    (co_await std::move(first)).canonical_name == "tcp.pace.test",
                    "A reply delivered to wrong waiter"
                );
            }
        );
        auto end = pace::deadline::after(1s);
        while (!idle_closed && !end.expired())
        {
            co_await io.sleep_for(5ms);
        }
        require(idle_closed, "idle TCP connection stayed open");
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
}

TEST_CASE("Low-CPU TCP batches handle a full-size DNS frame, cancellation and reversed replies")
{
    using namespace pace::dns;
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::low_cpu);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    const auto endpoint = listener.local_endpoint();
    tcp_pipeline pool;
    pace::cancellation_source cancel;
    auto pad_opt = [](std::string& packet)
    {
        const auto length = static_cast<unsigned>(65535 - packet.size() - 2);
        put16(packet, length);
        put16(packet, 12);
        put16(packet, length - 4);
        packet.resize(65535, '\0');
    };
    std::array<wire::question, 13> questions;
    for (std::size_t i = 0; i < questions.size(); ++i)
    {
        auto& q = questions[i];
        q = wire::encode(std::to_string(i) + ".batch.test", record_type::a, false);
        if (i == 3)
        {
            // A valid raw query with EDNS padding, between two groups of small queries.
            q.packet.resize(q.opt_rdlength);
            pad_opt(q.packet);
            q = wire::parse_query(q.packet);
        }
        q.id = 42; // Force collisions, including when retrying the cancelled transaction.
    }
    auto peer = [&]() -> pace::task<void>
    {
        auto stream = co_await listener.accept();
        std::set<unsigned> ids;
        std::vector<std::string> replies;
        bool large = false;
        for (std::size_t i = 0; i <= questions.size(); ++i)
        {
            if (i == questions.size())
            {
                cancel.request_cancellation();
            }
            const auto prefix = text_of(co_await stream.read_exact(2));
            const auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
            require(packet.size() >= 2, "short DNS transaction ID");
            require(ids.insert(get16(packet, 0)).second, "reused a pending or abandoned transaction ID");
            std::string name;
            unsigned type = 0;
            replies.push_back(make_reply(packet, name, type));
            if (packet.size() == 65535)
            {
                large = true;
                auto& reply = replies.back();
                reply[11] = 1;
                reply.append("\x00\x00\x29\x04\xd0\x00\x00\x00\x00", 9);
                pad_opt(reply);
            }
        }
        require(large, "lost the full-size query");
        std::string frames;
        for (auto it = replies.rbegin(); it != replies.rend(); ++it)
        {
            put16(frames, it->size());
            frames += *it;
        }
        co_await stream.write_all(pace::as_bytes(frames));
    };
    auto lookup = [&](std::size_t i) -> pace::task<void>
    {
        const auto& q = questions[i];
        if (i == 0)
        {
            try
            {
                (void)co_await pace::with_cancellation(cancel.token(), pool.exchange(endpoint, q, true, 1s));
                throw std::runtime_error("cancelled query completed");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::operation_canceled, "wrong cancellation error");
            }
        }
        const auto reply = co_await pool.exchange(endpoint, q, true, 1s);
        require(reply.name == q.name && reply.records.size() == 1, "reply delivered to the wrong waiter");
        require(!q.raw || reply.packet.size() == 65535, "truncated a full-size DNS reply");
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                for (std::size_t i = 0; i < questions.size(); ++i)
                {
                    (void)group.spawn(lookup(i));
                }
                co_return;
            }
        );
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Low-CPU TCP DNS delivers complete replies before a split prefix or payload")
{
    using namespace pace::dns;
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::low_cpu);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    const auto endpoint = listener.local_endpoint();
    tcp_pipeline pool;
    constexpr unsigned queries = 70; // More than one dispatch turn.
    pace::channel<bool> delivered(io, 2);
    const auto q = wire::encode("batch.test", record_type::a, false);
    auto lookup = [&]() -> pace::task<void>
    {
        const auto reply = co_await pool.exchange(endpoint, q, true, 1s);
        require(reply.records.size() == 1 && reply.name == q.name, "invalid batched DNS reply");
        (void)delivered.try_send(true);
    };
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(5s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                for (unsigned i = 0; i < queries; ++i)
                {
                    (void)group.spawn(lookup());
                }
                auto stream = co_await listener.accept();
                std::string frames;
                for (unsigned i = 0; i < queries; ++i)
                {
                    const auto prefix = text_of(co_await stream.read_exact(2));
                    const auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
                    std::string name;
                    unsigned type = 0;
                    const auto reply = make_reply(packet, name, type);
                    put16(frames, reply.size());
                    frames += reply;
                }
                // Keep the next frame incomplete until the preceding lookup has actually returned.
                const auto size = get16(frames, 0) + 2;
                const auto bytes = pace::as_bytes(frames);
                co_await stream.write_all(bytes.first(size + 1));
                (void)co_await delivered.receive();
                co_await stream.write_all(bytes.subspan(size + 1, size + 5));
                (void)co_await delivered.receive();
                co_await stream.write_all(bytes.subspan(2 * size + 6));
            }
        );
        io.stop();
    };
    io.spawn(run());
    io.run();
}

TEST_CASE("A cancelled queued TCP query releases its ID without sending a frame")
{
    using namespace pace::dns;
    for (auto profile : {pace::resource_profile::low_cpu, pace::resource_profile::balanced})
    {
        CAPTURE(pace::to_string(profile));
        pace::io_context io(pace::io_backend::automatic, profile);
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        const auto endpoint = listener.local_endpoint();
        tcp_pipeline pool;
        pace::cancellation_source cancel;
        auto lookup = [&](std::string_view name) -> pace::task<void>
        {
            auto q = wire::encode(name, record_type::a, false);
            q.id = 42;
            const auto reply = co_await pool.exchange(endpoint, q, true, 1s);
            require(reply.name == name && reply.records.size() == 1, "reply delivered to the wrong waiter");
        };
        auto middle = [&]() -> pace::task<void>
        {
            try
            {
                co_await pace::with_cancellation(cancel.token(), lookup("cancel.test"));
                throw std::runtime_error("cancelled query completed");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::operation_canceled, "wrong cancellation error");
            }
            co_await lookup("retry.test");
        };
        auto run = [&]() -> pace::task<void>
        {
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(lookup("first.test"));
                    (void)group.spawn(middle());
                    (void)group.spawn(lookup("last.test"));
                    // Yield behind the three lookups, ahead of the writer the first lookup will spawn.
                    co_await io.yield();
                    cancel.request_cancellation();

                    auto stream = co_await listener.accept();
                    std::string frames;
                    // ID 44 proves the middle lookup had claimed 43. Withhold all replies until its ID is reused.
                    constexpr std::array order{
                        std::pair{"first.test", 42U},
                        std::pair{"last.test", 44U},
                        std::pair{"retry.test", 43U},
                    };
                    for (const auto& [expected, id] : order)
                    {
                        const auto prefix = text_of(co_await stream.read_exact(2));
                        const auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
                        std::string name;
                        unsigned type = 0;
                        const auto reply = make_reply(packet, name, type);
                        require(name == expected, "sent a cancelled query or reordered the queue");
                        require(get16(packet, 0) == id, "incorrect queued transaction ID");
                        put16(frames, reply.size());
                        frames += reply;
                    }
                    co_await stream.write_all(pace::as_bytes(frames));
                }
            );
            io.stop();
        };
        io.spawn(run());
        io.run();
    }
}

TEST_CASE("A cancelled TCP transaction reserves its ID until the late reply")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    pace::dns::tcp_pipeline pool;
    pace::cancellation_source cancel;
    const auto endpoint = listener.local_endpoint();
    auto question = pace::dns::wire::encode("duplicate.test", pace::dns::record_type::a, false);
    bool sent = false, cancelled = false;
    auto read_frame = [](pace::tcp::stream& stream) -> pace::task<std::string>
    {
        auto prefix = text_of(co_await stream.read_exact(2));
        co_return text_of(co_await stream.read_exact(get16(prefix, 0)));
    };
    auto peer = [&]() -> pace::task<void>
    {
        auto stream = co_await listener.accept();
        auto first = co_await read_frame(stream);
        sent = true;
        auto second = co_await read_frame(stream);
        require(get16(first, 0) != get16(second, 0), "pipeline reused an outstanding ID");
        cancel.request_cancellation();
        while (!cancelled)
        {
            co_await io.sleep_for(1ms);
        }
        auto third = co_await read_frame(stream);
        require(get16(first, 0) != get16(third, 0), "pipeline reused the cancelled ID");
        std::string frames;
        for (const auto* query : {&first, &third, &second})
        {
            std::string name;
            unsigned type = 0;
            auto answer = make_reply(*query, name, type);
            put16(frames, answer.size());
            frames += answer;
        }
        co_await stream.write_all(pace::as_bytes(frames));
    };
    auto first = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await pace::with_cancellation(cancel.token(), pool.exchange(endpoint, question, false, 1s));
        }
        catch (const std::system_error& e)
        {
            cancelled = e.code() == std::errc::operation_canceled;
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(first());
                while (!sent)
                {
                    co_await io.sleep_for(1ms);
                }
                auto second = group.spawn(pool.exchange(endpoint, question, false, 1s));
                while (!cancelled)
                {
                    co_await io.sleep_for(1ms);
                }
                auto reply = co_await pool.exchange(endpoint, question, false, 1s);
                require(
                    reply.records.size() == 1 && (co_await std::move(second)).records.size() == 1,
                    "late reply disturbed the pipeline"
                );
            }
        );
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A stalled TCP pipeline is replaced while another query is waiting")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    resolver lookup(
        io,
        {.servers = {"127.0.0.1:" + std::to_string(listener.local_endpoint().port)},
         .plaintext = plaintext_transport::tcp,
         .timeout = 2s,
         .tries = 1}
    );
    auto peer = [&]() -> pace::task<void>
    {
        auto stalled = co_await listener.accept();
        auto stream = co_await listener.accept();
        auto prefix = text_of(co_await stream.read_exact(2));
        auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
        std::string name;
        unsigned type = 0;
        auto answer = make_reply(packet, name, type);
        std::string frame;
        put16(frame, answer.size());
        frame += answer;
        co_await stream.write_all(pace::as_bytes(frame));
    };
    auto timeout = [&](std::string name, std::chrono::milliseconds budget) -> pace::task<void>
    {
        try
        {
            (void)co_await pace::with_deadline(
                pace::deadline::after(budget),
                lookup.query(std::move(name), record_type::a)
            );
            FAIL("stalled peer returned a reply");
        }
        catch (const std::system_error& e)
        {
            CHECK(e.code() == std::errc::timed_out);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto waiting = group.spawn(timeout("waiting.test", 1500ms));
                co_await timeout("first.test", 80ms);
                co_await timeout("second.test", 80ms);
                co_await io.sleep_for(10ms);
                const auto reply = co_await pace::with_deadline(
                    pace::deadline::after(400ms),
                    lookup.query("fresh.test", record_type::a)
                );
                CHECK(reply.records.size() == 1);
                co_await std::move(waiting);
            }
        );
        io.stop();
    };
    io.spawn(client());
    io.spawn(peer());
    io.run();
}

TEST_CASE("TCP bounds sent IDs abandoned by cancellation while a waiter remains")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    const auto endpoint = listener.local_endpoint();
    tcp_pipeline pool;
    const auto question = wire::encode("cancel.test", record_type::a, false);
    pace::cancellation_source cancel;
    pace::channel<bool> first_sent(io, 1);
    auto read_frame = [](pace::tcp::stream& stream) -> pace::task<std::string>
    {
        const auto length = get16(text_of(co_await stream.read_exact(2)), 0);
        co_return text_of(co_await stream.read_exact(length));
    };
    auto peer = [&]() -> pace::task<void>
    {
        auto stalled = co_await listener.accept();
        (void)co_await read_frame(stalled);
        (void)first_sent.try_send(true);
        for (int i = 0; i < 64; ++i)
        {
            (void)co_await read_frame(stalled);
            cancel.request_cancellation();
        }
        auto fresh = co_await listener.accept();
        const auto packet = co_await read_frame(fresh);
        std::string name;
        unsigned type = 0;
        const auto answer = make_reply(packet, name, type);
        std::string frame;
        put16(frame, answer.size());
        frame += answer;
        co_await fresh.write_all(pace::as_bytes(frame));
    };
    auto failure = [](pace::task<wire::message> query) -> pace::task<std::error_code>
    {
        try
        {
            (void)co_await std::move(query);
            co_return std::error_code{};
        }
        catch (const std::system_error& e)
        {
            co_return e.code();
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto waiting = group.spawn(failure(pool.exchange(endpoint, question, false, 1s)));
                (void)co_await first_sent.receive();
                for (int i = 0; i < 64; ++i)
                {
                    cancel = pace::cancellation_source{};
                    auto abandoned = co_await failure(
                        pace::with_cancellation(cancel.token(), pool.exchange(endpoint, question, false, 1s))
                    );
                    CHECK(abandoned == std::errc::operation_canceled);
                }
                auto reply = co_await pace::with_deadline(
                    pace::deadline::after(500ms),
                    pool.exchange(endpoint, question, false, 1s)
                );
                CHECK(reply.records.size() == 1);
                auto retired = co_await std::move(waiting);
                CHECK(retired == std::errc::timed_out);
            }
        );
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Uncached UDP queries refresh their ID, source port and question case")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    std::set<unsigned> ids, ports;
    std::set<std::string> spellings;
    auto peer = [&]() -> pace::task<void>
    {
        for (unsigned i = 0; i < 8; ++i)
        {
            auto packet = co_await server.receive(1232);
            ids.insert(get16(text_of(packet.data), 0));
            ports.insert(packet.sender.port);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            spellings.insert(reply.substr(12, dns_name(name).size()));
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.max_ttl = 0s;
        options.randomize_case = true;
        pace::dns::resolver resolver(io, options);
        for (unsigned i = 0; i < 8; ++i)
        {
            (void)co_await resolver.query("randomization.pace.test.", pace::dns::record_type::a);
        }
        require(ids.size() > 1 && ports.size() > 1 && spellings.size() > 1, "resolver reused query entropy");
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Compressed alias targets inherit the original question suffix case")
{
    using namespace pace::dns;
    auto q = wire::encode("MiXeD.Example", record_type::cname, true, false);
    auto packet = q.packet;
    packet[2] = static_cast<char>(0x81);
    packet[7] = 1;
    append_record(packet, "\xc0\x0c", 5, "\3Alt\xc0\x12");
    const auto reply = wire::decode_reply(packet, q, true, false);
    REQUIRE(reply.has_value());
    REQUIRE(reply->records.size() == 1);
    const auto& rr = reply->records.front();
    CHECK(rr.owner == "MiXeD.Example");
    REQUIRE(rr.as_name());
    CHECK(*rr.as_name() == "Alt.Example");
}

TEST_CASE("Randomized questions preserve application name case for fresh and cached answers")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    io.spawn(nameserver(server, queries));
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.randomize_case = true;
        resolver lookup(io, options);
        for (const auto* spelling : {"MiXeD.Pace.Test", "mIxEd.PACE.test"})
        {
            const auto reply = co_await lookup.query(spelling, record_type::a);
            require(reply.records.size() == 1, "expected a single address record");
            CHECK(reply.records.front().owner == spelling);
            CHECK(reply.canonical_name == spelling);
        }
        CHECK(queries == 1);
        io.stop();
    };
    io.spawn(client());
    io.run();
}

TEST_CASE("UDP retries and discards responses from a different port, ID, name, case, type or class")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    pace::udp::socket other(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto peer = [&]() -> pace::task<void>
    {
        (void)co_await server.receive(1232);
        ++queries;
        // Drop the first query. Only the second attempt can receive an answer.
        auto packet = co_await server.receive(1232);
        ++queries;
        std::string name;
        unsigned type = 0;
        auto valid = make_reply(text_of(packet.data), name, type);
        auto wrong = valid;
        wrong.back() = 1;
        co_await other.send_to(pace::as_bytes(wrong), packet.sender);
        co_await server.send_to(packet.data, packet.sender); // Echoed query, QR clear.
        co_await server.send_to(pace::as_bytes(std::string_view(valid).substr(0, 13)), packet.sender);
        auto extra_question = valid;
        extra_question[5] = 2;
        co_await server.send_to(pace::as_bytes(extra_question), packet.sender);
        const auto end = 12 + dns_name(name).size();
        for (auto index : std::array<std::size_t, 5>{0, 13, 14, end + 1, end + 3})
        {
            auto mismatch = wrong;
            mismatch[index] ^= index == 14 ? 0x20 : 1;
            co_await server.send_to(pace::as_bytes(mismatch), packet.sender);
        }
        co_await server.send_to(pace::as_bytes(valid), packet.sender);
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.tries = 2;
        options.timeout = 3s;
        options.randomize_case = true;
        pace::dns::resolver resolver(io, options);
        auto answer = co_await resolver.resolve("source.pace.test.", pace::dns::family::ipv4);
        require(
            queries == 2 && contains(answer, pace::dns::family::ipv4, "192.0.2.42"),
            "response matching or retry failed"
        );
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A CNAME can lead into another packet but a cycle fails")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    auto peer = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 4; ++i)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            if (name != "target.test")
            {
                reply.resize(12 + dns_name(name).size() + 4);
                auto next = name == "start.test" ? "target.test" : name == "loop.test" ? "cycle.test" : "loop.test";
                append_record(reply, std::string_view("\xc0\x0c", 2), 5, dns_name(next));
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        // Leave time for both loopback replies before checking the cycle error.
        options.timeout = 3s;
        pace::dns::resolver resolver(io, options);
        auto answer = co_await resolver.query("start.test.", pace::dns::record_type::a);
        require(answer.canonical_name == "target.test", "CNAME chain lost its terminal name");
        try
        {
            (void)co_await resolver.query("loop.test.", pace::dns::record_type::a);
            throw std::runtime_error("CNAME loop accepted");
        }
        catch (const std::system_error& e)
        {
            require(e.code() == pace::dns::errc::bad_response, std::string("CNAME cycle returned ") + e.what());
        }
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("The cache caps positive TTLs and scopes NODATA to its query type")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto peer = [&]() -> pace::task<void>
    {
        try
        {
            for (;;)
            {
                auto packet = co_await server.receive(1232);
                ++queries;
                std::string name;
                unsigned type = 0;
                auto reply = make_reply(text_of(packet.data), name, type);
                if (type == 28)
                {
                    reply.resize(12 + dns_name(name).size() + 4);
                    reply[7] = 0;
                    reply[9] = 1;
                    std::string soa(22, '\0');
                    soa.back() = 30;
                    append_record(reply, dns_name("test"), 6, soa);
                }
                co_await server.send_to(pace::as_bytes(reply), packet.sender);
            }
        }
        catch (const std::system_error& e)
        {
            if (e.code() != std::errc::operation_canceled)
            {
                throw;
            }
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        // Cache expiry is tested separately from the time it takes the fixture to reply.
        options.timeout = 3s;
        options.max_ttl = 1s;
        pace::dns::resolver resolver(io, options);
        for (int i = 0; i < 2; ++i)
        {
            try
            {
                (void)co_await resolver.query("expiry.test.", pace::dns::record_type::aaaa);
                throw std::runtime_error("unexpected AAAA record");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == pace::dns::errc::no_data, "expected NODATA");
            }
            const auto answer = co_await resolver.query("expiry.test.", pace::dns::record_type::a);
            if (i == 1)
            {
                CHECK(answer.records.at(0).ttl <= 1s);
            }
        }
        require(queries == 2, "negative entry hid a positive type or missed the cache");
        co_await io.sleep_for(1010ms);
        (void)co_await resolver.query("expiry.test.", pace::dns::record_type::a);
        require(queries == 3, "positive answer outlived the cap");
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A cached address TTL is bounded by its alias and the reader's cap")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    auto peer = [&]() -> pace::task<void>
    {
        auto packet = co_await server.receive(1232);
        std::string name;
        unsigned type = 0;
        auto reply = make_reply(text_of(packet.data), name, type);
        // The CNAME has 10 seconds and the inline A record has 60.
        reply[12 + dns_name(name).size() + 4 + 9] = 10;
        co_await server.send_to(pace::as_bytes(reply), packet.sender);
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.max_ttl = 60s;
        resolver writer(io, options);
        (void)co_await writer.query("alias.pace.test.", record_type::a);
        const auto cached = co_await writer.query("alias.pace.test.", record_type::a);
        CHECK(cached.records.at(0).ttl <= 10s);
        options.max_ttl = 3s;
        resolver reader(io, options);
        const auto limited = co_await reader.query("alias.pace.test.", record_type::a);
        CHECK(limited.records.at(0).ttl <= 3s);
        io.stop();
    };
    io.spawn(client());
    io.spawn(peer());
    io.run();
}

TEST_CASE("NXDOMAIN after a CNAME belongs to the terminal name")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto peer = [&]() -> pace::task<void>
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            auto packet = co_await server.receive(1232);
            ++queries;
            const std::string name = "alias.test";
            auto reply = text_of(packet.data).substr(0, 12 + dns_name(name).size() + 4);
            reply[2] = static_cast<char>(0x81);
            reply[3] = static_cast<char>(0x83);
            reply[7] = reply[9] = 1;
            reply[11] = 0;
            append_record(reply, std::string_view("\xc0\x0c", 2), 5, dns_name("missing.test"));
            std::string soa(22, '\0');
            soa.back() = 30;
            append_record(reply, dns_name("test"), 6, soa);
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::dns::resolver resolver(io, configuration(server));
        for (const std::string name : {"alias.test", "missing.test"})
        {
            try
            {
                (void)co_await resolver.query(
                    name,
                    name == "alias.test" ? pace::dns::record_type::a : pace::dns::record_type::aaaa
                );
                throw std::runtime_error("unexpected positive answer");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == pace::dns::errc::not_found, "expected NXDOMAIN");
            }
        }
        require(queries == 1, "missing CNAME target was not cached");
        auto alias = co_await resolver.query("alias.test", pace::dns::record_type::cname);
        require(
            queries == 2 && alias.records.size() == 1 && alias.records.front().as_name(),
            "alias hidden by terminal NXDOMAIN"
        );
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Cancelling the first resolver leaves a joined lookup alive")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    auto bypass = configuration(server);
    bypass.max_ttl = 0s;
    pace::dns::resolver first(io, bypass), second(io, configuration(server));
    unsigned queries = 0;
    bool cancelled = false;
    auto peer = [&]() -> pace::task<void>
    {
        auto packet = co_await server.receive(1232);
        ++queries;
        while (!cancelled)
        {
            co_await io.sleep_for(1ms);
        }
        std::string name;
        unsigned type = 0;
        auto reply = make_reply(text_of(packet.data), name, type);
        co_await server.send_to(pace::as_bytes(reply), packet.sender);
        co_await nameserver(server, queries);
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto leader =
                    group.spawn(pending(first.resolve("shared.pace.test.", pace::dns::family::ipv4), cancelled));
                while (!queries)
                {
                    co_await io.sleep_for(1ms);
                }
                auto timer = io.call_after(15ms, [&] { first.cancel(); });
                auto answer = co_await second.query("shared.pace.test.", pace::dns::record_type::a);
                require(cancelled && queries == 1 && answer.records.size() == 1, "leader cancelled another subscriber");
                co_await std::move(leader);
            }
        );
        (void)co_await second.query("shared.pace.test.", pace::dns::record_type::a);
        require(queries == 1, "first subscriber's zero TTL cap discarded the second subscriber's cache entry");
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A subscriber deadline leaves a shared runtime query alive")
{
    pace::runtime workers(2);
    auto& io = workers.context(0);
    pace::udp::socket server(io, {"127.0.0.1", 0});
    auto options = configuration(server);
    options.timeout = 3s;
    unsigned queries = 0;
    bool expired = false;
    auto peer = [&]() -> pace::task<void>
    {
        auto packet = co_await server.receive(1232);
        ++queries;
        while (!expired)
        {
            co_await io.sleep_for(1ms);
        }
        std::string name;
        unsigned type = 0;
        auto reply = make_reply(text_of(packet.data), name, type);
        co_await server.send_to(pace::as_bytes(reply), packet.sender);
        co_await nameserver(server, queries);
    };
    auto remote = [&]() -> pace::task<void>
    {
        pace::dns::resolver resolver(workers.context(1), options);
        auto result = co_await resolver.query("worker.pace.test.", pace::dns::record_type::a);
        require(result.records.size() == 1, "worker lost the shared answer");
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::dns::resolver resolver(io, options);
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto first = group.spawn(pace::on(workers.context(1), remote));
                while (!queries)
                {
                    co_await io.sleep_for(1ms);
                }
                try
                {
                    (void)co_await pace::with_deadline(
                        pace::deadline::after(25ms),
                        resolver.query("WORKER.pace.test", pace::dns::record_type::a)
                    );
                }
                catch (const std::system_error& e)
                {
                    expired = e.code() == std::errc::timed_out;
                }
                require(expired, "subscriber ignored its caller's deadline");
                co_await std::move(first);
            }
        );
        (void)co_await resolver.query("worker.pace.test.", pace::dns::record_type::a);
        require(queries == 1, "runtime workers failed to share the request or cached result");
        workers.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    workers.run();
}

TEST_CASE("Happy Eyeballs interleaves families, staggers attempts and joins cancelled losers")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    auto peer = [&]() -> pace::task<void>
    {
        // Supply two addresses per family so the race must alternate families.
        std::array<pace::udp::packet, 2> packets;
        for (auto& packet : packets)
        {
            packet = co_await server.receive(1232);
        }
        for (auto expected : {1u, 28u})
        {
            for (const auto& packet : packets)
            {
                std::string name;
                unsigned type = 0;
                auto reply = make_reply(text_of(packet.data), name, type);
                if (type == expected)
                {
                    const auto rr = reply.substr(12 + dns_name(name).size() + 4);
                    reply[7] = 2;
                    reply += rr;
                    ++reply.back();
                    co_await server.send_to(pace::as_bytes(reply), packet.sender);
                }
            }
        }
    };
    std::vector<std::string> attempts;
    std::vector<std::chrono::steady_clock::time_point> starts;
    unsigned cancelled = 0;
    auto dial = [&](std::string address) -> pace::task<std::string>
    {
        attempts.push_back(address);
        starts.push_back(std::chrono::steady_clock::now());
        if (attempts.size() < 3)
        {
            try
            {
                co_await io.sleep_for(5s);
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::operation_canceled)
                {
                    ++cancelled;
                }
                throw;
            }
        }
        co_return address;
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.timeout = 3s;
        pace::dns::resolver resolver(io, options);
        // Make both answers available before dialing. UDP completion can span the
        // 50 ms resolution delay on a busy runner even when replies are sent together.
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto a = group.spawn(resolver.query("race.pace.test.", pace::dns::record_type::a));
                (void)co_await resolver.query("race.pace.test.", pace::dns::record_type::aaaa);
                (void)co_await std::move(a);
            }
        );
        auto winner = co_await pace::dns::detail::connect_hostname<std::string>(resolver, "race.pace.test.", dial);
        require(
            attempts == std::vector<std::string>{"2001:db8::2a", "192.0.2.42", "2001:db8::2b"},
            "address interleaving"
        );
        require(
            starts[1] - starts[0] >= 240ms && starts[2] - starts[1] >= 240ms,
            "pending connections were not staggered"
        );
        require(cancelled == 2 && winner == attempts.back(), "race returned before both losers were cancelled");
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Happy Eyeballs gives pending AAAA a resolution delay before dialing IPv4")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    std::chrono::steady_clock::time_point a_sent;
    auto peer = [&]() -> pace::task<void>
    {
        bool aaaa_received = false;
        std::string a_reply;
        pace::udp::endpoint a_sender;
        for (unsigned i = 0; i < 2; ++i)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            if (type == 1)
            {
                a_reply = std::move(reply);
                a_sender = std::move(packet.sender);
            }
            else if (type == 28)
            {
                aaaa_received = true;
            }
        }
        require(aaaa_received && !a_reply.empty(), "expected both A and AAAA questions");
        a_sent = std::chrono::steady_clock::now();
        co_await server.send_to(pace::as_bytes(a_reply), a_sender);
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.timeout = 3s;
        resolver lookup(io, options);
        auto dial = [&](std::string address) -> pace::task<std::string>
        {
            require(std::chrono::steady_clock::now() - a_sent >= 50ms, "IPv4 skipped the resolution delay");
            co_return address;
        };
        auto winner = co_await pace::with_deadline(
            pace::deadline::after(2s),
            detail::connect_hostname<std::string>(lookup, "race-delay.pace.test.", dial)
        );
        require(winner == "192.0.2.42", "pending AAAA blocked the IPv4 attempt");
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("DNS lookup is cancelled by cancel, resolver destruction or context stop")
{
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        CAPTURE(mode);
        cancellation(mode);
    }
}

TEST_CASE("cancelled DNS continuation can start a new lookup on its resolver")
{
    reentrant_cancellation(false);
}

TEST_CASE("cancelled DNS continuation can destroy its resolver")
{
    reentrant_cancellation(true);
}

TEST_CASE("cancelling a DNS TCP fallback closes its socket and keeps the resolver usable")
{
    tcp_cancellation();
}

TEST_CASE("lazy DNS lookup is cancelled when its resolver was destroyed first")
{
    pace::io_context io;
    bool cancelled = false;
    pace::task<pace::dns::resolution> work;
    {
        pace::dns::resolver resolver(io);
        work = resolver.resolve("127.0.0.1");
    }
    io.spawn(expired_owner(io, std::move(work), cancelled));
    io.run();
    require(cancelled, "lazy destroyed resolver");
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

TEST_CASE("DNS resolver configuration ignores invalid fields and follows the last search directive")
{
    using namespace pace::dns;
    static_assert(std::is_same_v<decltype(resolver_options::tries), std::optional<unsigned>>);
    system_config config;
    std::istringstream input(
        "; comment\r\n"
        "nameserver bad.test\r\n"
        "nameserver 192.0.2.1 # primary\r\n"
        "nameserver fe80::1%17\n"
        "domain old.test ignored.test\n"
        "search Corp.TEST. corp.test bad..test Lab.test ; comment\n"
        "search # missing argument\n"
        "options ndots:99 attempts:0 timeout:999 rotate unknown:1\n"
        "options ndots:garbage attempts: timeout:1ms no-rotate\n"
    );
    read_resolv_conf(input, config);
    REQUIRE(config.servers.size() == 2);
    CHECK(config.servers[0].address == "192.0.2.1");
    CHECK(config.servers[0].port == 53);
    CHECK(config.servers[1].family == pace::address_family::ipv6);
    CHECK(config.servers[1].scope_id == 17);
    CHECK(config.search == std::vector<std::string>{"Corp.TEST", "Lab.test"});
    CHECK(config.ndots == 15);
    CHECK(config.attempts == 1);
    CHECK(config.attempt_timeout == 30s);
    CHECK_FALSE(config.rotate);

    const auto label = std::string(63, 'x');
    const auto longest = label + '.' + label + '.' + label + '.' + std::string(61, 'y');
    CHECK(candidates(longest, config) == std::vector<std::string>{longest});
    auto explicit_servers = configuration_for({.servers = {"192.0.2.53:5353", "[::1]:5354"}, .tries = 3});
    CHECK(explicit_servers.attempts == 3);
    REQUIRE(explicit_servers.servers.size() == 2);
    CHECK(explicit_servers.servers[0].port == 5353);
    CHECK(explicit_servers.servers[1].port == 5354);
    CHECK(explicit_servers.search.empty());
    CHECK_THROWS_AS(configuration_for({.servers = {"[::1]:"}}), std::invalid_argument);
}

TEST_CASE("DNS hosts parser preserves aliases and deduplicates numeric addresses by family")
{
    using namespace pace::dns;
    const std::string fixture = "\xef\xbb\xbf"
                                "192.0.2.8 Primary.Test Alias.test # comment\r\n"
                                "192.0.2.8 Duplicate.Test alias.test\r\n"
                                "invalid-address Bad.Test alias.test\r\n"
                                "192.0.2.9 Bad..Test filtered.test\r\n"
                                "2001:0db8:0::1 V6.Test. Alias.test.\r\n"
                                "2001:db8::1 V6.Test alias.test\r\n"
                                "192.0.2.4 Other.test # alias.test\r\n";
    auto lookup = [&](std::string_view name, family requested)
    {
        std::istringstream input(fixture);
        return read_hosts(input, name, requested);
    };
    const auto both = lookup("ALIAS.test.", family::any);
    REQUIRE(both);
    CHECK(both->canonical_name == "Primary.Test");
    REQUIRE(both->addresses.size() == 2);
    CHECK(contains(*both, family::ipv4, "192.0.2.8"));
    CHECK(contains(*both, family::ipv6, "2001:db8::1"));
    const auto ipv6 = lookup("alias.test", family::ipv6);
    REQUIRE(ipv6);
    CHECK(ipv6->canonical_name == "V6.Test");
    CHECK(ipv6->addresses.size() == 1);
    CHECK_FALSE(lookup("primary.test", family::ipv6));
    CHECK_FALSE(lookup("filtered.test", family::any));
    CHECK_FALSE(lookup("comment", family::any));
    CHECK_FALSE(numeric_address(std::string("127.0.0.1\0garbage", 17)));
}

TEST_CASE("Windows DNS discovery preserves search order and unique scoped servers")
{
    using namespace pace::dns;
    using pace::address_family;
    system_config config;
    for (const auto* address : {"fec0:0:0:ffff::1", "fec0:0:0:ffff::2", "fec0:0:0:ffff::3", "fec0:0:0:ffff::4"})
    {
        add_windows_server(config, {address, 0, address_family::ipv6, 1});
    }
    for (auto scope : {1u, 2u, 1u})
    {
        add_windows_server(config, {"fe80::1", 0, address_family::ipv6, scope});
        add_windows_server(config, {"192.0.2.1", 0, address_family::ipv4});
    }
    REQUIRE(config.servers.size() == 4);
    CHECK(config.servers.at(0).address == "fec0:0:0:ffff::4");
    CHECK(config.servers.at(1).scope_id == 1);
    CHECK(config.servers.at(2).address == "192.0.2.1");
    CHECK(config.servers.at(2).port == 53);
    CHECK(config.servers.at(3).scope_id == 2);

    add_windows_search(config, " First.Example,second.example.  , bad..name ");
    add_windows_search(config, "primary.example");
    add_windows_search(config, "first.example");
    add_windows_search(config, "adapter.example");
    CHECK(
        config.search
        == std::vector<std::string>{"First.Example", "second.example", "primary.example", "adapter.example"}
    );
}

TEST_CASE("DNS loads native system configuration and the system hosts file")
{
    using namespace pace::dns;
    const auto config = configuration_for({});
    REQUIRE_FALSE(config.servers.empty());
    for (const auto& server : config.servers)
    {
        CHECK_FALSE(server.address.empty());
        CHECK(server.port != 0);
    }
    CHECK(configuration_for({.tries = 10}).attempts == 10);
    CHECK(configuration_for({.servers = {"192.0.2.1"}}).attempts == 2);

    const auto local = hosts_lookup("localhost", family::any);
#if !defined(_WIN32)
    std::ifstream input("/etc/hosts");
    const auto expected = read_hosts(input, "localhost", family::any);
    REQUIRE(local.has_value() == expected.has_value());
    if (expected)
    {
        CHECK(local->canonical_name == expected->canonical_name);
        CHECK(local->addresses.size() == expected->addresses.size());
    }
#else
    // Windows can leave the built-in localhost lines commented out.
    if (local)
    {
        CHECK_FALSE(local->canonical_name.empty());
        CHECK_FALSE(local->addresses.empty());
    }
#endif
}

TEST_CASE("Application default servers replace the platform servers until cleared")
{
    using namespace pace::dns;

    struct restore
    {
        ~restore()
        {
            set_default_servers({});
        }
    } cleanup;

    const auto platform = configuration_for({});
    set_default_servers({"192.0.2.53:5353", "[2001:db8::53]"});
    CHECK(default_servers() == std::vector<std::string>{"192.0.2.53:5353", "[2001:db8::53]"});
    const auto config = configuration_for({});
    REQUIRE(config.servers.size() == 2);
    CHECK(config.servers[0].address == "192.0.2.53");
    CHECK(config.servers[0].port == 5353);
    CHECK(config.servers[1].address == "2001:db8::53");
    CHECK(config.servers[1].port == 53);
    CHECK(config.search == platform.search);
    CHECK(config.server_key != platform.server_key);
    // Explicit resolver servers still take precedence.
    const auto explicit_servers = configuration_for({.servers = {"192.0.2.1"}});
    REQUIRE(explicit_servers.servers.size() == 1);
    CHECK(explicit_servers.servers[0].address == "192.0.2.1");
    // An invalid list is rejected and leaves the previous servers in place.
    CHECK_THROWS_AS(set_default_servers({"192.0.2.1", ""}), std::invalid_argument);
    CHECK_THROWS_AS(set_default_servers({"dns.example"}), std::invalid_argument);
    CHECK(default_servers().size() == 2);
    CHECK(configuration_for({}).server_key == config.server_key);
    set_default_servers({});
    CHECK(default_servers().empty());
    CHECK(configuration_for({}).server_key == platform.server_key);

    // A resolver with default options sends its queries to the application's server.
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    set_default_servers({"127.0.0.1:" + std::to_string(server.local_endpoint().port)});
    auto client = [&]() -> pace::task<void>
    {
        resolver lookup(io, {.timeout = 2s, .tries = 1});
        auto found = co_await lookup.resolve("address.pace.test", family::ipv4);
        CHECK(contains(found, family::ipv4, "192.0.2.42"));
        CHECK(queries > 0);
        io.stop();
    };
    io.spawn(nameserver(server, queries));
    io.spawn(client());
    io.run();
}

#ifdef __APPLE__
TEST_CASE("libresolv reports the servers of the resolver configuration file")
{
    // iOS reads its DNS servers through libresolv. On macOS, it reads the /etc/resolv.conf that configd writes.
    using namespace pace::dns;
    system_config from_file;
    std::ifstream input("/etc/resolv.conf");
    read_resolv_conf(input, from_file);
    system_config from_library;
    read_libresolv(from_library);
    if (from_file.servers.empty())
    {
        return; // No active network.
    }
    REQUIRE_FALSE(from_library.servers.empty());
    // libresolv keeps at most three servers.
    for (std::size_t i = 0; i < from_library.servers.size(); ++i)
    {
        REQUIRE(i < from_file.servers.size());
        CHECK(from_library.servers[i].address == from_file.servers[i].address);
        CHECK(from_library.servers[i].port == 53);
    }
}
#endif

TEST_CASE("DNS decodes typed RDATA and bounds each field by RDLENGTH")
{
    using namespace pace::dns;
    const auto decode = decode_record;
    auto a = decode(record_type::a, std::string_view("\xc0\0\x02\x01", 4));
    REQUIRE(a.as_address());
    CHECK(*a.as_address() == "192.0.2.1");
    const auto ipv6 = std::string("\x20\x01\x0d\xb8", 4) + std::string(11, '\0') + '\1';
    auto aaaa = decode(record_type::aaaa, ipv6);
    REQUIRE(aaaa.as_address());
    CHECK(*aaaa.as_address() == "2001:db8::1");
    for (auto type : {record_type::ptr, record_type::cname})
    {
        auto target = decode(type, "\xc0\x0c");
        REQUIRE(target.as_name());
        CHECK(*target.as_name() == "PaCe.Test");
        CHECK(target.as_address() == nullptr);
        CHECK(target.owner == "PaCe.Test");
    }
    auto mx = decode(record_type::mx, std::string_view("\0\x0a\xc0\x0c", 4));
    REQUIRE(mx.as_mx());
    CHECK(mx.as_mx()->preference == 10);
    CHECK(mx.as_mx()->exchange == "PaCe.Test");
    auto srv = decode(record_type::srv, std::string("\0\1\0\2\0\x50", 6) + dns_name("A.test"));
    REQUIRE(srv.as_srv());
    CHECK(srv.as_srv()->priority == 1);
    CHECK(srv.as_srv()->weight == 2);
    CHECK(srv.as_srv()->port == 80);
    CHECK(srv.as_srv()->target == "A.test");
    auto text = decode(record_type::txt, std::string_view("\x02hi\x01\0\0", 6));
    REQUIRE(text.as_txt());
    REQUIRE(text.as_txt()->size() == 3);
    CHECK(text_of(text.as_txt()->at(0)) == "hi");
    CHECK(text_of(text.as_txt()->at(1)) == std::string(1, '\0'));
    CHECK(text.as_txt()->at(2).empty());

    CHECK_THROWS_AS(decode(record_type::a, "abc"), std::system_error);
    CHECK_THROWS_AS(decode(record_type::aaaa, std::string(17, 'a')), std::system_error);
    CHECK_THROWS_AS(decode(record_type::cname, "\xc0"), std::system_error);
    CHECK_THROWS_AS(decode(record_type::ptr, std::string_view("\0extra", 6)), std::system_error);
    const auto compressed = decode(record_type::srv, std::string_view("\0\1\0\2\0\x50\xc0\x0c", 8));
    REQUIRE(compressed.as_srv());
    CHECK(compressed.as_srv()->target == "PaCe.Test");
    CHECK_THROWS_AS(decode(record_type::txt, "\x03hi"), std::system_error);
    CHECK_THROWS_AS(decode(record_type::txt, ""), std::system_error);
}

TEST_CASE("DNS NS and SOA expand names and keep answer and authority TTLs separate")
{
    using namespace pace::dns;
    const std::string fields("\x80\0\0\1\0\0\1\2\0\0\0\3\0\1\0\4\0\0\0\5", 20);
    for (const auto& suffix : {dns_name("PaCe.Test"), std::string("\xc0\x0c")})
    {
        const auto server = "\3Ns1" + suffix;
        const auto ns = decode_record(record_type::ns, server);
        REQUIRE(ns.as_ns());
        CHECK(ns.as_ns()->target == "Ns1.PaCe.Test");
        CHECK_FALSE(ns.as_raw());
        CHECK_FALSE(ns.as_soa());
        auto data = server;
        data.append("\x08ops.team").append(suffix).append(fields);
        const auto soa = decode_record(record_type::soa, data);
        REQUIRE(soa.as_soa());
        CHECK(soa.as_soa()->mname == "Ns1.PaCe.Test");
        CHECK(soa.as_soa()->rname == "ops\\046team.PaCe.Test");
        CHECK(soa.as_soa()->serial == 0x80000001u);
        CHECK(soa.as_soa()->refresh == 258);
        CHECK(soa.as_soa()->retry == 3);
        CHECK(soa.as_soa()->expire == 65540);
        CHECK(soa.as_soa()->minimum == 5);
        CHECK(soa.ttl == 60s);
        CHECK_FALSE(soa.as_raw());
        CHECK_THROWS_AS(decode_record(record_type::soa, data + '!'), std::system_error);
        CHECK_THROWS_AS(decode_record(record_type::soa, data.substr(0, data.size() - 1)), std::system_error);
        CHECK_THROWS_AS(decode_record(record_type::ns, server + '!'), std::system_error);
    }
    CHECK_THROWS_AS(decode_record(record_type::ns, "\xc0"), std::system_error);
    CHECK_THROWS_AS(decode_record(record_type::soa, "\xc0\x0c\xc0"), std::system_error);

    const auto header = response_question("PaCe.Test", record_type::a, 0, 1);
    for (const auto minimum : {0u, 5u, 70u})
    {
        auto packet = header;
        auto data = "\3ns1\xc0\x0c\4mail\xc0\x0c" + fields;
        data.back() = static_cast<char>(minimum);
        append_record(packet, "\xc0\x0c", 6, data);
        const auto reply = wire::decode(packet);
        CHECK(reply.records.empty());
        REQUIRE(reply.negative.size() == 1);
        CHECK(reply.negative.front().zone == "PaCe.Test");
        CHECK(reply.negative.front().ttl == std::min(60u, minimum));
    }
    auto malformed = header;
    append_record(malformed, "\xc0\x0c", 6, "\xc0\x0c\xc0\x0c" + fields + '!');
    CHECK(wire::decode(malformed).negative.empty());
}

TEST_CASE("DNS names can reuse labels from earlier NS, SOA and legacy name records")
{
    using namespace pace::dns;
    const auto query = wire::encode("PaCe.Test", record_type::ns, true, false);
    auto packet = query.packet;
    packet[2] = static_cast<char>(0x81);
    packet[7] = 4;
    auto pointer = [](std::size_t offset)
    {
        std::string bytes;
        put16(bytes, 0xc000u | static_cast<unsigned>(offset));
        return bytes;
    };
    const auto ns = pointer(packet.size() + 12);
    append_record(packet, "\xc0\x0c", 2, "\3ns1\xc0\x0c");
    const auto mailbox = pointer(packet.size() + 12 + ns.size());
    append_record(packet, "\xc0\x0c", 6, ns + "\4mail\xc0\x0c" + std::string(20, '\0'));
    const auto legacy = mailbox + "\3old\xc0\x0c";
    const auto second = pointer(packet.size() + 12 + mailbox.size());
    append_record(packet, "\xc0\x0c", 14, legacy);
    append_record(packet, "\xc0\x0c", 2, second);
    const auto reply = wire::decode_reply(packet, query, true, false);
    REQUIRE(reply);
    REQUIRE(reply->records.size() == 4);
    REQUIRE(reply->records[1].as_soa());
    CHECK(reply->records[1].as_soa()->mname == "ns1.PaCe.Test");
    CHECK(reply->records[1].as_soa()->rname == "mail.PaCe.Test");
    REQUIRE(reply->records[2].as_raw());
    CHECK(text_of(*reply->records[2].as_raw()) == legacy);
    REQUIRE(reply->records[3].as_ns());
    CHECK(reply->records[3].as_ns()->target == "old.PaCe.Test");
}

TEST_CASE("DNS CAA and TLSA keep binary fields and reject incomplete RDATA")
{
    using namespace pace::dns;
    const std::string binary("\0\xff\xc0\x0c", 4);
    const auto property = decode_record(record_type::caa, "\x80\5IsSuE" + binary);
    REQUIRE(property.as_caa());
    CHECK(property.as_caa()->flags == 128);
    CHECK(property.as_caa()->tag == "IsSuE");
    CHECK(text_of(property.as_caa()->value) == binary);
    CHECK_FALSE(property.as_tlsa());
    CHECK_FALSE(property.as_raw());
    const auto empty = decode_record(record_type::caa, std::string_view("\0\3x42", 5));
    REQUIRE(empty.as_caa());
    CHECK(empty.as_caa()->value.empty());
    for (const auto& invalid : {"", "\x80", "\x80\1", "\x80\5issu", "\x80\1-", "\x80\1\xff"})
    {
        CHECK_THROWS_AS(decode_record(record_type::caa, invalid), std::system_error);
    }
    CHECK_THROWS_AS(decode_record(record_type::caa, std::string_view("\0\0", 2)), std::system_error);

    const auto digest = binary + std::string(28, '\x12');
    const auto association = decode_record(record_type::tlsa, "\3\1\1" + digest);
    REQUIRE(association.as_tlsa());
    CHECK(association.as_tlsa()->usage == 3);
    CHECK(association.as_tlsa()->selector == 1);
    CHECK(association.as_tlsa()->matching_type == 1);
    CHECK(text_of(association.as_tlsa()->association_data) == digest);
    CHECK_FALSE(association.as_caa());
    CHECK_FALSE(association.as_raw());
    for (std::size_t length = 0; length <= 3; ++length)
    {
        CHECK_THROWS_AS(decode_record(record_type::tlsa, std::string_view("\3\1\1", length)), std::system_error);
    }
    const auto future = decode_record(record_type::tlsa, "\xff\xfe\xfd" + binary);
    REQUIRE(future.as_tlsa());
    CHECK(future.as_tlsa()->matching_type == 253);
    CHECK(text_of(future.as_tlsa()->association_data) == binary);
}

TEST_CASE("DNS opaque RDATA preserves empty values and keeps exhaustive record visitors compatible")
{
    using namespace pace::dns;
    using original_data = std::
        variant<std::string, std::vector<std::vector<std::byte>>, mail_exchange, service_location, service_binding>;
    static_assert(std::is_same_v<decltype(record::data), original_data>);
    const record legacy{"PaCe.Test", record_type::a, 60s, std::string("192.0.2.1")};
    const auto copy = std::visit([](const auto& value) -> original_data { return value; }, legacy.data);
    CHECK(std::get<std::string>(copy) == "192.0.2.1");
    CHECK_FALSE(legacy.extension);
    CHECK_FALSE(legacy.as_raw());
    constexpr auto type = static_cast<record_type>(65280);
    for (const auto& data : {std::string{}, std::string("\xc0\x0c\0\xff", 4)})
    {
        const auto rr = decode_record(type, data);
        CHECK(rr.type == type);
        CHECK(rr.ttl == 60s);
        REQUIRE(rr.as_raw());
        CHECK(text_of(*rr.as_raw()) == data);
        CHECK_FALSE(rr.as_ns());
        CHECK_FALSE(rr.as_soa());
        CHECK_FALSE(rr.as_caa());
        CHECK_FALSE(rr.as_tlsa());
        CHECK_FALSE(rr.as_name());
    }
    CHECK(to_string(record_type::ns) == "NS");
    CHECK(to_string(record_type::soa) == "SOA");
    CHECK(to_string(record_type::tlsa) == "TLSA");
    CHECK(to_string(static_cast<record_type>(257)) == "CAA");
    CHECK(to_string(type) == "TYPE65280");
    CHECK(to_string(static_cast<record_type>(65535)) == "TYPE65535");
}

TEST_CASE("DNS HTTPS and SVCB preserve unknown parameters and expose typed service parameters")
{
    using namespace pace::dns;
    auto param = [](std::string& data, unsigned key, std::string_view bytes)
    {
        put16(data, key);
        put16(data, static_cast<unsigned>(bytes.size()));
        data += bytes;
    };

    for (auto type : {record_type::svcb, record_type::https})
    {
        auto decode = [type](std::string_view rdata)
        {
            auto packet = response_question("pace.test", type, 1);
            append_record(packet, "\xc0\x0c", static_cast<unsigned>(type), rdata);
            return wire::decode(packet).records.at(0);
        };
        const auto priority_target = std::string("\0\1", 2) + dns_name("Alt.Pace.Test");
        auto data = priority_target;
        const std::string ech("\0\5\xfe\x01\0\1\xaa", 7);
        param(data, 0, std::string_view("\0\x03", 2));
        param(data, 1, "\2h3\2h2");
        param(data, 2, "");
        param(data, 3, "\x20\xfb");
        param(data, 4, std::string_view("\xc0\0\x02\x42", 4));
        param(data, 5, ech);
        param(data, 6, std::string("\x20\x01\x0d\xb8", 4) + std::string(11, '\0') + '\1');
        param(data, 65280, "private");
        const auto rr = decode(data);
        const auto* binding = rr.as_service_binding();
        REQUIRE(binding);
        CHECK(binding->priority == 1);
        CHECK(binding->target == "Alt.Pace.Test");
        CHECK(text_of(binding->parameters.back().value) == "private");
        CHECK(binding->alpn() == std::vector<std::string>{"h3", "h2"});
        CHECK(binding->port() == 8443);
        CHECK(binding->ipv4hint() == std::vector<std::string>{"192.0.2.66"});
        CHECK(binding->ipv6hint() == std::vector<std::string>{"2001:db8::1"});
        REQUIRE(binding->ech());
        CHECK(text_of(*binding->ech()) == ech);

        auto alias_data = std::string(2, '\0') + dns_name("alias.test");
        alias_data += '\xff';
        const auto alias = decode(alias_data);
        REQUIRE(alias.as_service_binding());
        CHECK(alias.as_service_binding()->target == "alias.test");
        CHECK(alias.as_service_binding()->parameters.empty());

        const auto empty_record = decode(std::string_view("\0\1\0", 3));
        const auto* empty = empty_record.as_service_binding();
        REQUIRE(empty);
        CHECK(empty->target == ".");
        CHECK(empty->alpn().empty());
        CHECK_FALSE(empty->port());
        CHECK(empty->ipv4hint().empty());
        CHECK(empty->ipv6hint().empty());
        CHECK_FALSE(empty->ech());

        const auto bad_params = std::vector<std::pair<unsigned, std::string>>{
            {0, std::string("\0\x03", 2)}, // mandatory key missing
            {0, std::string("\0\0", 2)},   // mandatory cannot list itself
            {1, ""},
            {1, std::string(1, '\0')},
            {1, "\x03h2"},
            {2, ""}, // alpn required
            {2, "unexpected"},
            {3, "\x50"},
            {4, "abc"},
            {5, ech.substr(0, 6)},                 // truncated ECHConfigList
            {5, std::string("\0\4\xfe\1\0\1", 6)}, // truncated ECHConfig payload
            {6, std::string(15, 'x')},
            {65535, ""}
        };
        for (const auto& [key, bytes] : bad_params)
        {
            CAPTURE(key);
            auto bad = priority_target;
            param(bad, key, bytes);
            CHECK_THROWS_AS(decode(bad), std::system_error);
        }
        CHECK_THROWS_AS(decode(data + data.substr(priority_target.size())), std::system_error);
        CHECK_THROWS_AS(decode(data.substr(0, data.size() - 1)), std::system_error);
        CHECK_THROWS_AS(decode(std::string_view("\0\1\xc0\x0c", 4)), std::system_error);
    }
}

TEST_CASE("DNS names validate compression boundaries and preserve case and escaped octets")
{
    using namespace pace::dns;
    auto q = wire::encode("MiXeD.Embedded\\046Dot.\\000.", record_type::a, false);
    CHECK(q.name == "MiXeD.Embedded\\046Dot.\\000");
    CHECK(
        q.packet.substr(12, 26)
        == std::string_view(
            "\5MiXeD\x0c"
            "Embedded.Dot\1\0\0\0\1\0\1",
            26
        )
    );
    q.packet[2] = static_cast<char>(0x81);
    auto decoded = wire::decode(q.packet);
    CHECK(decoded.name == q.name);
    CHECK(wire::matches(decoded, q, true));
    auto lowercase = wire::encode("mixed.embedded\\046dot.\\000", record_type::a, false);
    lowercase.id = q.id;
    CHECK(wire::matches(decoded, lowercase, false));
    CHECK_FALSE(wire::matches(decoded, lowercase, true));
    auto randomized = wire::encode("MiXeD.Embedded\\046Dot.\\000", record_type::a, true);
    randomized.packet[2] = q.packet[2];
    CHECK(wire::matches(wire::decode(randomized.packet), randomized, true));

    CHECK(wire::encode(R"(a\+01.escaped\.)", record_type::a, false).name == "a+01.escaped\\046");
    CHECK(wire::encode(R"(a\\.)", record_type::a, false).name == "a\\092");
    CHECK(wire::classify_name(R"(a\.onion)") == wire::special_domain::ordinary);
    CHECK(candidates(R"(a\.)", {.search = {"test"}}) == std::vector<std::string>{"a\\046.test", "a\\046"});

    for (auto bad : {"", "..", "a..b", "a..", "a\\25", "a\\256", "a\\", "a b"})
    {
        CHECK_THROWS_AS(wire::encode(bad, record_type::a, false), std::invalid_argument);
    }
    CHECK_THROWS_AS(wire::encode(std::string(64, 'a'), record_type::a, false), std::invalid_argument);
    const auto label = std::string(63, 'a');
    const auto longest = label + "." + label + "." + label + "." + std::string(61, 'b');
    CHECK(wire::decode(response_question(longest, record_type::a)).name == longest);
    CHECK_THROWS_AS(wire::encode(longest + 'b', record_type::a, false), std::invalid_argument);

    const auto header = response_question("MiXeD.Example", record_type::a, 1);
    auto valid = header;
    auto owner = std::string("\3www\xc0\x12", 6);
    append_record(valid, owner, 1, std::string_view("\xc0\0\x02\x01", 4));
    CHECK(wire::decode(valid).records.at(0).owner == "www.Example");
    for (std::size_t i = 0; i < valid.size(); ++i)
    {
        CHECK_THROWS_AS(wire::decode(std::string_view(valid).substr(0, i)), std::system_error);
    }
    for (auto offset :
         {0u, 13u, 20u, 0x3fffu, static_cast<unsigned>(header.size()), static_cast<unsigned>(header.size() + 2)})
    {
        auto packet = header;
        owner.clear();
        put16(owner, 0xc000 | offset);
        append_record(packet, owner, 1, std::string_view("\xc0\0\x02\x01", 4));
        CHECK_THROWS_AS(wire::decode(packet), std::system_error);
    }
    auto loop = header;
    owner = "\1x";
    put16(owner, 0xc000 | static_cast<unsigned>(header.size()));
    append_record(loop, owner, 1, std::string_view("\xc0\0\x02\x01", 4));
    CHECK_THROWS_AS(wire::decode(loop), std::system_error);
    auto overflow = response_question(longest, record_type::a, 1);
    append_record(overflow, "\1x\xc0\x0c", 1, std::string_view("\xc0\0\x02\x01", 4));
    CHECK_THROWS_AS(wire::decode(overflow), std::system_error);

    // Each owner points to the previous one. A valid chain can exceed 128 pointers.
    auto chain = response_question("MiXeD.Example", record_type::a, 160);
    unsigned last = 12;
    for (unsigned i = 0; i < 160; ++i)
    {
        owner.clear();
        put16(owner, 0xc000 | last);
        last = static_cast<unsigned>(chain.size());
        append_record(chain, owner, 1, std::string_view("\xc0\0\x02\x01", 4));
    }
    CHECK(wire::decode(chain).records.back().owner == "MiXeD.Example");
}

TEST_CASE("DNS EDNS and record sections enforce type-specific boundaries")
{
    using namespace pace::dns;
    auto packet = response_question(".", record_type::a, 0, 0, 1);
    const auto header = packet;
    const std::string_view root("\0", 1);
    const std::string_view option("\xfd\xe8\0\x02\xab\xcd", 6);
    append_record(packet, root, 41, option, 128, 0x0101);
    auto message = wire::decode(packet);
    REQUIRE(message.extension);
    CHECK(message.rcode == 16);
    CHECK(message.extension->udp_size == 512);
    CHECK(message.extension->version == 1);
    CHECK(message.extension->flags == 60);
    CHECK_THROWS_AS(wire::decode(packet + '!'), std::system_error);
    packet[11] = 2;
    append_record(packet, root, 41, "", 1232);
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);

    packet = header;
    append_record(packet, "\xc0\x0c", 41, option, 1232);
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);
    packet = header;
    append_record(packet, root, 41, option.substr(0, 5), 1232);
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);
    packet = header;
    append_record(packet, root, 41, option.substr(0, 3), 1232);
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);

    packet = response_question(".", record_type::a, 1);
    append_record(packet, root, 41, "", 1232);
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);
    packet = response_question(".", record_type::a, 0, 1, 1);
    const auto ns = static_cast<unsigned>(packet.size() + 11);
    append_record(packet, root, 2, dns_name("NS.example"));
    std::string owner;
    put16(owner, 0xc000 | ns);
    append_record(packet, owner, 1, std::string_view("\xc0\0\x02\x01", 4));
    CHECK_NOTHROW(wire::decode(packet));
    packet.pop_back();
    CHECK_THROWS_AS(wire::decode(packet), std::system_error);
    packet = header;
    append_record(packet, root, 1, "abc");
    CHECK_NOTHROW(wire::decode(packet));
    for (bool additional : {false, true})
    {
        auto mixed = response_question("pace.test", record_type::a, additional ? 1 : 2, 0, additional ? 1 : 0);
        append_record(mixed, "\xc0\x0c", 1, std::string_view("\xc0\0\2\1", 4));
        append_record(mixed, "\xc0\x0c", 65, std::string_view("\0\1\0\xff", 4));
        const auto decoded = wire::decode(mixed);
        REQUIRE(decoded.records.size() == 1);
        CHECK(decoded.records.front().type == record_type::a);
    }

    // Later names cannot point into a record whose RDATA failed validation.
    auto invalid_target = response_question(".", record_type::a, 2);
    const auto offset = static_cast<unsigned>(invalid_target.size()) + 12;
    append_record(invalid_target, "\xc0\x0c", 12, dns_name("target") + "extra");
    std::string reference;
    put16(reference, 0xc000 | offset);
    append_record(invalid_target, reference, 1, std::string_view("\xc0\0\2\1", 4));
    CHECK_THROWS_AS(wire::decode(invalid_target), std::system_error);

    // With TC set, the resolver only inspects the fully validated question before retrying.
    packet[2] = static_cast<char>(0x83);
    packet.pop_back();
    CHECK((wire::decode(packet).flags & 0x0200) != 0);
    CHECK_THROWS_AS(wire::decode(std::string_view(packet).substr(0, 15)), std::system_error);
}

TEST_CASE("Braced endpoints preserve the client options overloads")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener local(io, {"127.0.0.1", 0});
            const auto port = local.local_endpoint().port;
            // Padding keeps an accidental string(pointer, port) construction safe to test.
            static constexpr char loopback[65536] = "127.0.0.1";
            auto first = co_await pace::tcp::connect({loopback, port}, {});
            CHECK(first.remote_endpoint().port == port);
            auto second = co_await pace::tcp::connect(pace::as_result, {loopback, port}, {});
            REQUIRE(second);
            CHECK(second.value().remote_endpoint().port == port);
        }
    );
}

TEST_CASE("The root suffix preserves bare-name search order")
{
    using namespace pace::dns;
    system_config config;
    std::istringstream input("search lab.test . corp.test .\n");
    read_resolv_conf(input, config);
    CHECK(candidates("db", config) == std::vector<std::string>{"db.lab.test", "db", "db.corp.test"});
    CHECK(
        candidates("db.test", config) == std::vector<std::string>{"db.test", "db.test.lab.test", "db.test.corp.test"}
    );
}

TEST_CASE("Localhost and onion resolution never reach the configured server")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned queries = 0;
    auto client = [&]() -> pace::task<void>
    {
        resolver lookup(io, configuration(server));
        auto local = co_await lookup.resolve("app.LoCaLhOsT.");
        CHECK(contains(local, family::ipv4, "127.0.0.1"));
        CHECK(contains(local, family::ipv6, "::1"));
        auto v6 = co_await lookup.resolve("app.localhost", family::ipv6);
        CHECK(v6.addresses.size() == 1);
        CHECK(contains(v6, family::ipv6, "::1"));
        for (const std::string name : {"service.OnIoN.", "service.\\111nion"})
        {
            try
            {
                (void)co_await lookup.query(name, record_type::txt);
                FAIL("onion query succeeded");
            }
            catch (const std::system_error& e)
            {
                CHECK(e.code() == errc::not_found);
            }
            try
            {
                (void)co_await lookup.resolve(name);
                FAIL("onion address lookup succeeded");
            }
            catch (const std::system_error& e)
            {
                CHECK(e.code() == errc::not_found);
            }
        }
        CHECK(queries == 0);
        io.stop();
    };
    io.spawn(nameserver(server, queries));
    io.spawn(client());
    io.run();
}

TEST_CASE("A CNAME into onion is rejected before accepting an inline address or following it")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    std::vector<std::string> questions;
    auto peer = [&]() -> pace::task<void>
    {
        for (;;)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            questions.push_back(name);
            if (name == "inline.test" || name == "follow.test")
            {
                reply.resize(12 + dns_name(name).size() + 4);
                append_record(reply, std::string_view("\xc0\x0c", 2), 5, dns_name("service.onion"));
                if (name == "inline.test")
                {
                    reply[7] = 2;
                    append_record(reply, dns_name("service.onion"), 1, std::string(4, '\1'));
                }
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        resolver lookup(io, configuration(server));
        for (const std::string name : {"inline.test", "follow.test"})
        {
            try
            {
                (void)co_await lookup.query(name, record_type::a);
                FAIL("onion alias resolved");
            }
            catch (const std::system_error& e)
            {
                CHECK(e.code() == errc::not_found);
            }
        }
        CHECK(questions == std::vector<std::string>{"inline.test", "follow.test"});
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A usable address survives a stalled family while another subscriber keeps waiting")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned questions = 0;
    auto peer = [&]() -> pace::task<void>
    {
        std::optional<pace::udp::packet> delayed;
        for (int i = 0; i < 2; ++i)
        {
            auto packet = co_await server.receive(1232);
            ++questions;
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            if (type == 1)
            {
                co_await server.send_to(pace::as_bytes(reply), packet.sender);
            }
            else
            {
                delayed.emplace(std::move(packet));
            }
        }
        co_await io.sleep_for(350ms);
        REQUIRE(delayed.has_value());
        std::string name;
        unsigned type = 0;
        auto reply = make_reply(text_of(delayed.value().data), name, type);
        co_await server.send_to(pace::as_bytes(reply), delayed.value().sender);
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.tries = 10;
        resolver short_lookup(io, options);
        options.timeout = 2s;
        resolver long_lookup(io, options);
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto sibling = group.spawn(long_lookup.resolve("family.test", family::ipv6));
                auto ready = co_await short_lookup.resolve("family.test");
                CHECK(contains(ready, family::ipv4, "192.0.2.42"));
                CHECK(contains(co_await std::move(sibling), family::ipv6, "2001:db8::2a"));
            }
        );
        CHECK(questions == 2);
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A cached IPv6 answer leaves a slow IPv4 cache refresh running after the grace")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    pace::channel<bool> release(io, 1);
    unsigned questions = 0;
    auto peer = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 2; ++i)
        {
            auto packet = co_await server.receive(1232);
            ++questions;
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            if (type == 1)
            {
                // The first dual-stack lookup must return before IPv4 can answer.
                (void)co_await release.receive();
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.timeout = 700ms;
        resolver lookup(io, options);
        (void)co_await lookup.resolve("refresh.test.", family::ipv6);
        const auto start = std::chrono::steady_clock::now();
        auto first = co_await lookup.resolve("refresh.test.");
        CHECK(std::chrono::steady_clock::now() - start < 350ms);
        CHECK(first.addresses.size() == 1);
        (void)release.try_send(true);
        co_await io.sleep_for(100ms);
        // Different retry settings preclude joining the first flight. Only a published cache entry can answer.
        options.tries = 2;
        resolver cached_reader(io, options);
        CHECK(contains(co_await cached_reader.resolve("refresh.test.", family::ipv4), family::ipv4, "192.0.2.42"));
        CHECK((co_await cached_reader.resolve("refresh.test.")).addresses.size() == 2);
        CHECK(questions == 2);
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("EDNS FORMERR gets one plain retry on the same server")
{
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    std::vector<unsigned> extensions;
    auto peer = [&]() -> pace::task<void>
    {
        for (;;)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            auto count = get16(text_of(packet.data), 10);
            extensions.push_back(count);
            if (count || name == "reject.test")
            {
                reply.resize(12 + dns_name(name).size() + 4);
                reply[7] = 0;
                reply[3] = static_cast<char>(0x81);
            }
            else
            {
                CHECK(packet.data.size() == 12 + dns_name(name).size() + 4);
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::dns::resolver lookup(io, configuration(server));
        CHECK(contains(
            co_await lookup.resolve("legacy.test", pace::dns::family::ipv4),
            pace::dns::family::ipv4,
            "192.0.2.42"
        ));
        try
        {
            (void)co_await lookup.query("reject.test", pace::dns::record_type::a);
            FAIL("FORMERR accepted");
        }
        catch (const std::system_error& e)
        {
            CHECK(e.code() == std::error_code(2, pace::dns::error_category()));
        }
        CHECK(extensions == std::vector<unsigned>{1, 0, 1, 0});
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("An alias TTL can expire before the terminal response arrives")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    unsigned aliases = 0, targets = 0;
    auto peer = [&]() -> pace::task<void>
    {
        for (;;)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            if (name == "start.test")
            {
                ++aliases;
                reply.resize(12 + dns_name(name).size() + 4);
                auto offset = reply.size();
                append_record(reply, std::string_view("\xc0\x0c", 2), 5, dns_name("target.test"));
                reply[offset + 9] = 1;
            }
            else if (++targets == 1)
            {
                continue; // The next attempt arrives after the one-second alias TTL.
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        options.timeout = 3s;
        options.tries = 2;
        resolver lookup(io, options);
        for (int i = 0; i < 2; ++i)
        {
            CHECK((co_await lookup.query("start.test.", record_type::a)).canonical_name == "target.test");
        }
        CHECK(aliases == 2);
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("An original hosts entry precedes every search domain")
{
    using namespace pace::dns;
    system_config config;
    std::istringstream resolv("search office.test\n");
    read_resolv_conf(resolv, config);
    auto expand = [&]
    {
        FAIL_CHECK("hosts hit expanded the search list");
        return candidates("printer", config);
    };
    auto search = prepare_search("printer", family::any, expand, printer_hosts);
    REQUIRE(search.local.has_value());
    CHECK(contains(search.local.value(), family::ipv4, "192.0.2.3"));
    CHECK(search.names == std::vector<std::string>{"printer"});
    CHECK(candidates("service.onion", config) == std::vector<std::string>{"service.onion"});
    CHECK(candidates("service.localhost", config) == std::vector<std::string>{"service.localhost"});
}

TEST_CASE("Happy Eyeballs races only addresses of the first resolving search candidate")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::udp::socket server(io, {"127.0.0.1", 0});
    std::vector<std::string> questions;
    auto peer = [&]() -> pace::task<void>
    {
        for (;;)
        {
            auto packet = co_await server.receive(1232);
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(text_of(packet.data), name, type);
            questions.push_back(name);
            if (name == "db.empty.test" || (name == "db.corp.test" && type == 28))
            {
                reply.resize(12 + dns_name(name).size() + 4);
                reply[7] = 0;
            }
            co_await server.send_to(pace::as_bytes(reply), packet.sender);
        }
    };
    bool refuse = false;
    auto dial = [&](std::string address) -> pace::task<std::string>
    {
        if (refuse)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_refused));
        }
        co_return address;
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        // This test exercises search order, so allow for a busy runner to deliver the DNS replies.
        options.timeout = 3s;
        resolver lookup(io, options);
        system_config config;
        config.search = {"empty.test", "corp.test", "lab.test"};
        const std::string hostname = "db";
        auto search = prepare_search(hostname, family::any, [&] { return candidates(hostname, config); });
        auto connect = [&] { return detail::connect_candidates<std::string>(lookup, hostname, search, dial); };
        const auto winner = co_await connect();
        CHECK(winner == "192.0.2.42");
        CHECK(questions == std::vector<std::string>{"db.empty.test", "db.empty.test", "db.corp.test", "db.corp.test"});
        refuse = true;
        try
        {
            (void)co_await connect();
            FAIL("connection refusal was ignored");
        }
        catch (const std::system_error& e)
        {
            CHECK(e.code() == std::errc::connection_refused);
        }
        CHECK(std::count(questions.begin(), questions.end(), "db.lab.test") == 0);
        io.stop();
    };
    io.spawn(peer());
    io.spawn(pace::with_deadline(pace::deadline::after(10s), client()));
    io.run();
}

TEST_CASE("A queued TCP cancellation skips the frame and releases its transaction ID")
{
    using namespace pace::dns;
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto endpoint = listener.local_endpoint();
    tcp_pipeline pool;
    pace::cancellation_source cancel;
    auto dropped = wire::encode("dropped.test", record_type::a, false);
    auto kept = wire::encode("kept.test", record_type::a, false);
    kept.id = dropped.id + 1;
    auto replacement = wire::encode("replacement.test", record_type::a, false);
    replacement.id = dropped.id;
    std::vector<std::string> questions;
    auto peer = [&]() -> pace::task<void>
    {
        auto stream = co_await listener.accept();
        for (;;)
        {
            auto prefix = text_of(co_await stream.read_exact(2));
            auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
            std::string name;
            unsigned type = 0;
            auto reply = make_reply(packet, name, type);
            questions.push_back(name);
            if (name == "dropped.test")
            {
                continue; // Never acknowledge the cancelled ID.
            }
            if (name == "replacement.test")
            {
                CHECK(get16(packet, 0) == dropped.id);
            }
            std::string frame;
            put16(frame, reply.size());
            frame += reply;
            co_await stream.write_all(pace::as_bytes(frame));
            if (name == "replacement.test")
            {
                co_return;
            }
        }
    };
    auto abandon = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await pace::with_cancellation(cancel.token(), pool.exchange(endpoint, dropped, false, 1s));
            FAIL("query survived cancellation");
        }
        catch (const std::system_error& e)
        {
            CHECK(e.code() == std::errc::operation_canceled);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto keep = group.spawn(pool.exchange(endpoint, kept, false, 1s));
                auto drop = group.spawn(abandon());
                // Both exchanges have queued their frames before the writer gets its turn.
                co_await io.yield();
                cancel.request_cancellation();
                co_await std::move(drop);
                (void)co_await std::move(keep);
                (void)co_await pool.exchange(endpoint, replacement, false, 1s);
            }
        );
        CHECK(questions == std::vector<std::string>{"kept.test", "replacement.test"});
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("A TCP negative and UDP positives for the same name coexist in the cache")
{
    using namespace pace::dns;
    pace::io_context io;
    auto [listener, server] = bind_nameservers(io);
    unsigned tcp = 0, udp = 0;
    auto peer = [&]() -> pace::task<void>
    {
        auto stream = co_await listener.accept();
        for (;;)
        {
            auto prefix = text_of(co_await stream.read_exact(2));
            auto packet = text_of(co_await stream.read_exact(get16(prefix, 0)));
            ++tcp;
            auto reply = packet.substr(0, 12 + dns_name("split.test").size() + 4);
            reply[2] = static_cast<char>(0x81);
            reply[3] = static_cast<char>(0x83);
            reply[9] = 1;
            reply[11] = 0;
            std::string soa(22, '\0');
            soa.back() = 30;
            append_record(reply, dns_name("test"), 6, soa);
            std::string frame;
            put16(frame, reply.size());
            frame += reply;
            co_await stream.write_all(pace::as_bytes(frame));
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(server);
        resolver datagrams(io, options);
        options.plaintext = pace::dns::plaintext_transport::tcp;
        resolver stream(io, options);
        (void)co_await datagrams.query("split.test.", record_type::a);
        for (int i = 0; i < 2; ++i)
        {
            try
            {
                (void)co_await stream.query("split.test.", record_type::a);
                FAIL("TCP negative resolved");
            }
            catch (const std::system_error& e)
            {
                CHECK(e.code() == errc::not_found);
            }
            (void)co_await datagrams.query("split.test.", record_type::a);
            (void)co_await datagrams.query("split.test.", record_type::aaaa);
        }
        CHECK(tcp == 1);
        CHECK(udp == 2);
        io.stop();
    };
    io.spawn(peer());
    io.spawn(nameserver(server, udp));
    io.spawn(client());
    io.run();
}

TEST_CASE("TCP hostname connect reaches an IPv4-only listener on localhost")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener local(io, {"127.0.0.1", 0});
            auto port = local.local_endpoint().port;
            auto stream =
                co_await pace::with_deadline(pace::deadline::after(2s), pace::tcp::connect("localhost", port));
            CHECK(stream.remote_endpoint().port == port);
            auto peer = co_await local.accept();
            CHECK(peer.remote_endpoint().address == "127.0.0.1");
        }
    );
}

TEST_CASE("DoT EDNS options pad the DNS message and decode stream keepalive")
{
    using namespace pace::dns;
    for (const auto& name : {std::string("a.test"), std::string(45, 'a') + '.' + std::string(45, 'b')})
    {
        const auto query = wire::encode(name, record_type::a, false);
        const auto packet = wire::dot_packet(query);
        const auto rdlength = query.packet.size() - 2;
        REQUIRE(packet.size() >= rdlength + 10);
        CHECK(get16(query.packet, rdlength) == 0);
        CHECK(packet.size() == 128);
        CHECK(packet.substr(0, rdlength) == query.packet.substr(0, rdlength));
        CHECK(get16(packet, rdlength) == packet.size() - query.packet.size());
        CHECK(get16(packet, rdlength + 2) == 11);
        CHECK(get16(packet, rdlength + 4) == 0);
        CHECK(get16(packet, rdlength + 6) == 12);
        CHECK(get16(packet, rdlength + 8) == packet.size() - rdlength - 10);
        CHECK(packet.find_first_not_of('\0', rdlength + 10) == std::string::npos);
    }
    auto decode = [](std::string_view option)
    {
        auto packet = response_question(".", record_type::a, 0, 0, 1);
        append_record(packet, std::string_view("\0", 1), 41, option, 1232);
        return wire::decode(packet);
    };
    CHECK(decode(std::string_view("\0\x0b\0\x02\x12\x34", 6)).extension.value().keepalive == 0x1234);
    CHECK(decode(std::string_view("\0\x0b\0\x02\0\0", 6)).extension.value().keepalive == 0);
    CHECK_FALSE(decode(std::string_view("\0\x0b\0\0", 4)).extension.value().keepalive);
    CHECK_FALSE(decode(std::string_view("\0\x0b\0\x01\x12", 5)).extension.value().keepalive);
    CHECK_THROWS_AS(decode(std::string_view("\0\x0b\0\x02\x12", 5)), std::system_error);
}

TEST_CASE("TCP-only resolver uses TCP and scopes its results separately from UDP")
{
    pace::io_context io;
    auto [listener, udp] = bind_nameservers(io);
    unsigned tcp_queries = 0, udp_queries = 0;
    io.spawn(tcp_nameserver(listener, tcp_queries));
    io.spawn(nameserver(udp, udp_queries));
    auto client = [&]() -> pace::task<void>
    {
        auto options = configuration(udp);
        pace::dns::resolver datagrams(io, options);
        options.plaintext = pace::dns::plaintext_transport::tcp;
        pace::dns::resolver stream(io, options);
        (void)co_await datagrams.query("address.pace.test.", pace::dns::record_type::a);
        (void)co_await stream.query("address.pace.test.", pace::dns::record_type::a);
        (void)co_await stream.query("second.pace.test.", pace::dns::record_type::a);
        require(tcp_queries == 2 && udp_queries == 1, "explicit TCP lookup used UDP, cached or missed the reply");
        io.stop();
    };
    io.spawn(client());
    io.run();
}

#ifdef PACE_HAS_DNS_ENCRYPTED
namespace
{
using dot_stream = pace::tls::stream;

std::string dot_fixture(const char* name)
{
    std::ifstream input(pace::test::certificates() / name, std::ios::binary);
    require(input.good(), "missing DoT certificate fixture");
    return {std::istreambuf_iterator<char>(input), {}};
}

pace::tls::config dot_identity()
{
    const auto pem = dot_fixture("localhost-key.pem");
    return {
        .identity = std::make_shared<pace::crypto::credentials>(
            pace::crypto::certificates_from_pem(dot_fixture("localhost-chain.pem")),
            pace::as_bytes(pem)
        )
    };
}

pace::tls::config dot_trust()
{
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(dot_fixture("ca.pem")).at(0));
    return {.trust = std::move(trust)};
}

TEST_CASE("a peer bad_certificate alert never permits an anonymous DNS retry")
{
    pace::run(
        []() -> pace::task<void>
        {
            bool retried = false;
            auto dial = []() -> pace::task<int>
            {
                auto client = pace::tls::session::client(dot_trust(), "localhost");
                (void)client.start();
                constexpr std::array record{
                    std::byte{21},
                    std::byte{3},
                    std::byte{3},
                    std::byte{0},
                    std::byte{2},
                    std::byte{2},
                    std::byte{42}
                };
                (void)client.receive(record);
                co_return 0;
            };
            auto retry = [&]() -> pace::task<int>
            {
                retried = true;
                co_return 1;
            };
            auto result = co_await pace::dns::establish(dial(), retry, true, pace::deadline::after(1s));
            CHECK_FALSE(result);
            CHECK_FALSE(retried);
        }
    );
}

TEST_CASE("opportunistic DoH and DoQ retries omit client credentials")
{
    auto config = dot_identity();
    config.select_client_identity = [&config](const pace::tls::client_certificate_request&) { return config.identity; };
    const auto retry = pace::dns::without_authentication(config);
    CHECK(retry.insecure_skip_verify);
    CHECK_FALSE(retry.identity);
    CHECK_FALSE(retry.select_client_identity);
    CHECK(config.identity);
    CHECK(config.select_client_identity);
}

pace::task<void> dot_reply(dot_stream& stream, std::optional<unsigned> keepalive = {}, bool malformed = false)
{
    const auto prefix = text_of(co_await pace::read_exact(stream, 2));
    const auto request = text_of(co_await pace::read_exact(stream, get16(prefix, 0)));
    std::string name;
    unsigned type = 0;
    auto reply = make_reply(request, name, type);
    const auto opt = 12 + dns_name(name).size() + 4;
    require(request.size() >= opt + 19 && request.size() % 128 == 0, "missing DNS padding");
    require(get16(request, opt + 11) == 11 && get16(request, opt + 13) == 0, "missing DoT keepalive request");
    require(get16(request, opt + 15) == 12, "DoT padding must be the last option");
    if (keepalive)
    {
        reply[11] = 1;
        std::string option("\0\x0b\0\x02", 4);
        put16(option, keepalive.value());
        append_record(reply, std::string_view("\0", 1), 41, option, 1232);
    }
    if (malformed)
    {
        ++reply[1]; // Wrong ID on an established TLS connection.
    }
    std::string frame;
    put16(frame, reply.size());
    frame += reply;
    co_await stream.write_all(pace::as_bytes(frame));
}

pace::dns::resolver_options dot_options(const pace::tcp::listener& listener)
{
    return {
        .servers = {"127.0.0.1:" + std::to_string(listener.local_endpoint().port)},
        .upstream = pace::dns::dns_over_tls("localhost", dot_trust()),
        .timeout = 2s,
        .tries = 1,
        .max_ttl = 0s
    };
}
} // namespace

TEST_CASE("DoT reuses a TLS connection, honors keepalive expiry and recovers from stale EOF")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool expired = false;
    auto peer = [&]() -> pace::task<void>
    {
        {
            dot_stream stream(co_await listener.accept(), dot_identity());
            co_await stream.handshake();
            co_await dot_reply(stream);
            co_await dot_reply(stream, 1);
            try
            {
                std::array<char, 1> input{};
                require(co_await stream.read_some(pace::as_writable_bytes(input)) == 0, "reused an expired DoT stream");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::protocol_error, "expected EOF on the expired DoT stream");
            }
            expired = true;
        }
        for (auto timeout : {std::optional<unsigned>{0}, std::optional<unsigned>{}, std::optional<unsigned>{}})
        {
            dot_stream stream(co_await listener.accept(), dot_identity());
            co_await stream.handshake();
            co_await dot_reply(stream, timeout);
            if (timeout == 0)
            {
                std::array<char, 1> input{};
                try
                {
                    require(
                        co_await stream.read_some(pace::as_writable_bytes(input)) == 0,
                        "reused a zero-idle stream"
                    );
                }
                catch (const std::system_error& e)
                {
                    require(e.code() == std::errc::protocol_error, "expected immediate DoT EOF for zero keepalive");
                }
            }
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::dns::resolver resolver(io, dot_options(listener));
        for (int i = 0; i < 5; ++i)
        {
            if (i == 2)
            {
                co_await io.sleep_for(200ms);
                require(expired, "DoT ignored the advertised idle timeout");
            }
            (void)co_await resolver.query("address.pace.test.", pace::dns::record_type::a);
        }
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("DoT authenticates when configured and only the opportunistic profile can retry without verification")
{
    using pace::dns::privacy_profile;
    bool opportunistic = false, unnamed = false;
    SUBCASE("strict certificate name mismatch")
    {
    }
    SUBCASE("opportunistic retries after a name mismatch")
    {
        opportunistic = true;
    }
    SUBCASE("opportunistic can start without an authentication name")
    {
        opportunistic = unnamed = true;
    }
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    pace::channel<bool> rejected(io, 1);
    unsigned failed = 0;
    auto peer = [&]() -> pace::task<void>
    {
        if (!unnamed)
        {
            dot_stream stream(co_await listener.accept(), dot_identity());
            try
            {
                co_await stream.handshake();
                throw std::runtime_error("DoT sent a query with the wrong certificate name");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::protocol_error, "expected TLS certificate rejection");
                ++failed;
                (void)rejected.try_send(true);
            }
        }
        if (opportunistic)
        {
            dot_stream stream(co_await listener.accept(), dot_identity());
            co_await stream.handshake();
            co_await dot_reply(stream);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = dot_options(listener);
        options.upstream = pace::dns::dns_over_tls(
            unnamed ? "" : "wrong.pace.test",
            dot_trust(),
            {.profile = opportunistic ? privacy_profile::opportunistic : privacy_profile::strict}
        );
        pace::dns::resolver resolver(io, std::move(options));
        try
        {
            (void)co_await resolver.query("address.pace.test.", pace::dns::record_type::a);
            require(opportunistic && failed == (unnamed ? 0u : 1u), "DoT did not follow its authentication profile");
        }
        catch (const std::system_error& e)
        {
            require(!opportunistic && e.code() == std::errc::protocol_error, "unexpected DoT authentication failure");
        }
        if (!opportunistic)
        {
            (void)co_await rejected.receive();
        }
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("Opportunistic DoT only falls back after TLS establishment fails and honors cancellation")
{
    using pace::dns::privacy_profile;
    enum class outcome
    {
        plaintext,
        cancelled,
        malformed
    };
    auto expected = outcome::plaintext;
    SUBCASE("stalled TLS handshake leaves time for plaintext on a separate port")
    {
    }
    SUBCASE("cancelling a handshake sends no plaintext")
    {
        expected = outcome::cancelled;
    }
    SUBCASE("an invalid DNS response after handshake sends no plaintext")
    {
        expected = outcome::malformed;
    }
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto [plaintext_listener, udp] = bind_nameservers(io);
    unsigned queries = 0;
    io.spawn(nameserver(udp, queries));
    auto peer = [&]() -> pace::task<void>
    {
        auto socket = co_await listener.accept();
        if (expected == outcome::malformed)
        {
            dot_stream stream(std::move(socket), dot_identity());
            co_await stream.handshake();
            co_await dot_reply(stream, {}, true);
        }
        else
        {
            require(
                (co_await socket.read_exact(1)).front() == std::byte{0x16},
                "DoT port received something other than TLS"
            );
            try
            {
                co_await io.sleep_for(2s);
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::operation_canceled, "unexpected handshake fixture error");
            }
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        auto options = dot_options(listener);
        options.upstream = pace::dns::dns_over_tls(
            "localhost",
            dot_trust(),
            {.profile = privacy_profile::opportunistic, .plaintext_port = udp.local_endpoint().port}
        );
        pace::dns::resolver resolver(io, std::move(options));
        try
        {
            const auto budget = expected == outcome::cancelled ? 50ms : 2s;
            (void)co_await pace::with_deadline(
                pace::deadline::after(budget),
                resolver.query("address.pace.test.", pace::dns::record_type::a)
            );
            require(expected == outcome::plaintext && queries == 1, "unexpected opportunistic plaintext lookup");
        }
        catch (const std::system_error& e)
        {
            require(
                (expected == outcome::cancelled && e.code() == std::errc::timed_out)
                    || (expected == outcome::malformed && e.code() == pace::dns::errc::bad_response),
                "unexpected DoT failure"
            );
        }
        if (expected != outcome::plaintext)
        {
            co_await io.sleep_for(20ms);
            require(queries == 0, "DoT leaked a plaintext DNS query");
        }
        io.stop();
    };
    io.spawn(peer());
    io.spawn(client());
    io.run();
}

TEST_CASE("DoT rejects invalid authentication and overlapping plaintext ports")
{
    using namespace pace::dns;
    CHECK_THROWS_AS((void)dns_over_tls(""), std::invalid_argument);
    CHECK_THROWS_AS((void)dns_over_tls("localhost."), std::invalid_argument);
    CHECK_THROWS_AS((void)dns_over_tls(".", {}, {.profile = privacy_profile::opportunistic}), std::invalid_argument);
    CHECK_THROWS_AS((void)dns_over_tls("localhost", {.insecure_skip_verify = true}), std::invalid_argument);
    CHECK_THROWS_AS(
        (void)dns_over_tls("localhost", {}, {.profile = static_cast<privacy_profile>(99)}),
        std::invalid_argument
    );
    CHECK_THROWS_AS(
        (void)dns_over_tls("", {}, {.profile = privacy_profile::opportunistic, .plaintext_port = 853}),
        std::invalid_argument
    );
    pace::io_context io;
    resolver_options config{.servers = {"127.0.0.1:53"}, .upstream = dns_over_tls("localhost")};
    CHECK_THROWS_AS(resolver(io, config), std::invalid_argument);
    config.servers = {"127.0.0.1:5533"};
    config.upstream =
        dns_over_tls("localhost", {}, {.profile = privacy_profile::opportunistic, .plaintext_port = 5533});
    CHECK_THROWS_AS(resolver(io, config), std::invalid_argument);
}
#endif

#if defined(PACE_HAS_DOH) || defined(PACE_HAS_DOQ)
namespace
{
std::string encrypted_answer(std::string_view query, std::string& name)
{
    unsigned type = 0;
    auto response = make_reply(query, name, type);
    const auto opt = 12 + dns_name(name).size() + 4;
    require(get16(query, 0) == 0, "encrypted DNS query used a nonzero message ID");
    require(query.size() % 128 == 0 && query.size() >= opt + 15, "missing encrypted DNS padding");
    require(
        get16(query, opt + 11) == 12 && opt + 15 + get16(query, opt + 13) == query.size(),
        "encrypted DNS sent an unexpected EDNS option"
    );
    return response;
}

pace::task<void> check_encrypted_answer(pace::dns::resolver& resolver, std::string name)
{
    auto answer = co_await resolver.query(std::move(name), pace::dns::record_type::a);
    require(
        answer.records.size() == 1 && *answer.records.front().as_address() == "192.0.2.42",
        "encrypted DNS lost the answer"
    );
}
} // namespace
#endif

#ifdef PACE_HAS_DOH
TEST_CASE("DoH bootstrap yields to deadlines, retries failures and caches success")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto calls = std::make_shared<std::atomic<unsigned>>(0);
            auto bootstrap = std::make_shared<pace::dns::bootstrap_addresses>(
                [calls]() -> std::vector<pace::tcp::endpoint>
                {
                    if (++*calls == 1)
                    {
                        std::this_thread::sleep_for(120ms);
                        throw std::system_error(std::make_error_code(std::errc::host_unreachable));
                    }
                    return {{"127.0.0.1", 443}};
                }
            );
            bool timed_out = false;
            try
            {
                (void)co_await pace::with_deadline(pace::deadline::after(30ms), bootstrap->get());
            }
            catch (const std::system_error& error)
            {
                timed_out = error.code() == std::errc::timed_out;
            }
            require(timed_out, "bootstrap stalled the reactor");
            bool failed = false;
            try
            {
                (void)co_await bootstrap->get();
            }
            catch (const std::system_error& error)
            {
                failed = error.code() == std::errc::host_unreachable;
            }
            require(failed, "bootstrap did not report the failed lookup");
            const auto first = co_await bootstrap->get();
            const auto cached = co_await bootstrap->get();
            require(
                first.size() == 1 && cached.size() == 1 && *calls == 2,
                "bootstrap cached a failure or missed a success"
            );
        }
    );
}
#endif

#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
namespace
{
std::string decode_doh_get(std::string_view target)
{
    constexpr std::string_view prefix = "/dns-query?dns=";
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    require(target.starts_with(prefix), "unexpected DoH GET target");
    target.remove_prefix(prefix.size());
    std::string data;
    unsigned bits = 0, pending = 0;
    for (const char ch : target)
    {
        const auto index = alphabet.find(ch);
        require(index != std::string_view::npos, "DoH GET did not use unpadded base64url");
        pending = (pending << 6) | static_cast<unsigned>(index);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            data.push_back(static_cast<char>(pending >> bits));
        }
    }
    return data;
}
} // namespace

TEST_CASE("DoH GET and POST reuse HTTP/2 and cap DNS TTLs by HTTP freshness")
{
    using pace::dns::doh_method;
    for (const auto method : {doh_method::get, doh_method::post})
    {
        INFO("DoH method: ", method == doh_method::get ? "GET" : "POST");
        pace::run(
            [method]() -> pace::task<void>
            {
                pace::tls::config security;
                const auto certs = pace::test::certificates();
                pace::tls::use_certificate_chain(
                    security,
                    (certs / "localhost.pem").string(),
                    (certs / "localhost-key.pem").string()
                );
                security.alpn = {"h2"};
                auto ipv4 = pace::tcp::listen({"127.0.0.1", 0});
                const auto port = ipv4.local_endpoint().port;
                // System bootstrap can return either loopback address first.
                auto ipv6 = pace::tcp::listen({"::1", port});
                const auto uri = "https://localhost:" + std::to_string(port) + "/dns-query{?dns}";
                pace::dns::resolver_options settings;
                settings.upstream =
                    pace::dns::dns_over_https(uri, dot_trust(), {.method = method, .prefer_http3 = false});
                // Exercise system bootstrap on POST and explicitly configured bootstrap on GET.
                if (method == doh_method::get)
                {
                    settings.servers = {"127.0.0.1"};
                }
                auto& io = pace::this_context();
                pace::dns::resolver resolver(io, settings);
                unsigned cached = 0, uncached = 0, negative = 0, connections = 0;
                auto handler = pace::http::make_handler(
                    [&](const pace::http::request& request)
                    {
                        require(request.header("accept") == "application/dns-message", "missing DoH Accept");
                        if (method == doh_method::post)
                        {
                            require(
                                request.method == "POST" && request.target == "/dns-query"
                                    && request.header("content-type") == "application/dns-message",
                                "invalid DoH POST"
                            );
                        }
                        else
                        {
                            require(request.method == "GET" && request.body.empty(), "invalid DoH GET");
                        }
                        const auto query = method == doh_method::post ? request.body : decode_doh_get(request.target);
                        std::string name;
                        auto body = encrypted_answer(query, name);
                        pace::http::response response{
                            .body = std::move(body),
                            .content_type = "application/dns-message"
                        };
                        response.headers.push_back({"age", "2"});
                        if (name == "cached.pace.test")
                        {
                            ++cached;
                            response.headers.push_back({"cache-control", "max-age=6"});
                        }
                        else if (name == "missing.pace.test")
                        {
                            ++negative;
                        }
                        else
                        {
                            ++uncached;
                            response.headers.push_back({"cache-control", "max-age=200, no-store"});
                        }
                        return response;
                    }
                );
                const auto serve = [&](pace::tcp::listener& listener) -> pace::task<void>
                {
                    auto stream = co_await listener.accept();
                    ++connections;
                    pace::tls::stream secure(std::move(stream), security);
                    co_await secure.handshake();
                    co_await pace::http2::serve_connection(std::move(secure), handler);
                };
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn([&] { return serve(ipv4); });
                        (void)group.spawn([&] { return serve(ipv6); });
                        using pace::dns::record_type;
                        const auto first = co_await resolver.query("cached.pace.test.", record_type::a);
                        const auto second = co_await resolver.query("cached.pace.test.", record_type::a);
                        require(
                            first.records.front().ttl == 4s && second.records.front().ttl <= 4s && cached == 1,
                            "DoH ignored max-age or Age"
                        );
                        for (int i = 0; i < 2; ++i)
                        {
                            co_await check_encrypted_answer(resolver, "uncached.pace.test.");
                            try
                            {
                                (void)co_await resolver.query("missing.pace.test.", record_type::a);
                                throw std::runtime_error("DoH lost NXDOMAIN");
                            }
                            catch (const std::system_error& error)
                            {
                                require(error.code() == pace::dns::errc::not_found, "unexpected DoH NXDOMAIN failure");
                            }
                        }
                        require(uncached == 2 && negative == 2, "DoH cached no-store or stale negative answers");
                        require(connections == 1, "DoH opened multiple HTTP/2 connections");
                        group.cancel();
                    }
                );
            }
        );
    }
}

TEST_CASE("DoH uses authenticated HTTP/2 with UDP dropped and presents the configured client identity")
{
    for (unsigned mode : {0u, 1u, 2u})
    {
        pace::run(
            [mode]() -> pace::task<void>
            {
                const bool opportunistic = mode == 1;
                const bool mutual_tls = mode == 2;
                const auto certs = pace::test::certificates();
                pace::tls::config security;
                pace::tls::use_certificate_chain(
                    security,
                    (certs / "localhost.pem").string(),
                    (certs / "localhost-key.pem").string()
                );
                security.alpn = {"h2"};
                auto trust = dot_trust();
                bool tls12 = false;
                if (mutual_tls)
                {
                    security.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
                    pace::tls::load_verify_file(security, (certs / "client-ca.pem").string());
                    security.client_auth = pace::tls::client_authentication::require;
                    pace::tls::use_certificate_chain(
                        trust,
                        (certs / "client-ecdsa.pem").string(),
                        (certs / "client-ecdsa-key.pem").string()
                    );
                    trust.version = pace::tls::protocol_version::tls12;
                    trust.key_log = [&](std::string_view line) { tls12 |= line.starts_with("CLIENT_RANDOM "); };
                }
                auto [tcp, sink] = bind_nameservers(pace::this_context());
                const auto port = tcp.local_endpoint().port;
                auto plaintext = pace::udp::bind({"127.0.0.1", 0});
                pace::dns::resolver_options settings;
                settings.servers = {"127.0.0.1"};
                settings.tries = 1;
                settings.timeout = 400ms;
                settings.upstream = pace::dns::dns_over_https(
                    "https://localhost:" + std::to_string(port) + "/dns-query",
                    std::move(trust),
                    {.profile =
                         opportunistic ? pace::dns::privacy_profile::opportunistic : pace::dns::privacy_profile::strict,
                     .plaintext_port = plaintext.local_endpoint().port,
                     .prefer_http3 = true}
                );
                pace::dns::resolver resolver(pace::this_context(), settings);
                unsigned encrypted = 0, plain = 0;
                const auto handler = pace::http::make_handler(
                    [&](const pace::http::request& request)
                    {
                        ++encrypted;
                        std::string name;
                        return pace::http::response{
                            .body = encrypted_answer(request.body, name),
                            .content_type = "application/dns-message"
                        };
                    }
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(2s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(nameserver(plaintext, plain));
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            {
                                auto socket = co_await tcp.accept();
                                pace::tls::stream secure(std::move(socket), security);
                                co_await secure.handshake();
                                co_await pace::http2::serve_connection(std::move(secure), handler);
                            }
                        );
                        co_await check_encrypted_answer(resolver, "address.pace.test.");
                        require(encrypted == 1 && plain == 0, "DoH fell back despite available HTTP/2");
                        require(!mutual_tls || tls12, "DoH ignored the TLS version limit");
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif

#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP3)
TEST_CASE("A cancelled DoH HTTP/3 lookup leaves no initializing pool")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = dot_identity();
            identity.alpn = {"h3"};
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            pace::quic::detail::driver::limit_initial_streams(listener, 64, 0);
            const auto port = listener.local_endpoint().port;
            pace::dns::resolver_options settings;
            settings.servers = {"127.0.0.1"};
            settings.tries = 1;
            settings.upstream = pace::dns::dns_over_https(
                "https://localhost:" + std::to_string(port) + "/dns-query",
                dot_trust(),
                {.prefer_http3 = true}
            );
            pace::dns::resolver resolver(io, settings);
            std::optional<pace::quic::connection> accepted;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto first =
                        group.spawn([&]() -> pace::task<void> { accepted.emplace(co_await listener.accept()); });
                    bool timed_out = false;
                    try
                    {
                        co_await pace::with_deadline(
                            pace::deadline::after(100ms),
                            check_encrypted_answer(resolver, "first.pace.test.")
                        );
                    }
                    catch (const std::system_error& error)
                    {
                        timed_out = error.code() == std::errc::timed_out;
                    }
                    co_await std::move(first);
                    require(timed_out && accepted, "did not cancel during HTTP/3 setup");
                    pace::quic::detail::driver::limit_initial_streams(listener, 64, 64);
                    const auto handler = pace::http::make_handler(
                        [](const pace::http::request& request)
                        {
                            std::string name;
                            return pace::http::response{
                                .body = encrypted_answer(request.body, name),
                                .content_type = "application/dns-message"
                            };
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await listener.accept();
                            co_await pace::http3::serve_connection(std::move(connection), handler);
                        }
                    );
                    co_await check_encrypted_answer(resolver, "second.pace.test.");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP3)
TEST_CASE("DoH over HTTP/3 retries a refused POST with its original query")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = dot_identity();
            identity.alpn = {"h3"};
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            const auto port = listener.local_endpoint().port;
            pace::dns::resolver_options settings;
            settings.servers = {"127.0.0.1"};
            settings.tries = 1;
            settings.upstream = pace::dns::dns_over_https(
                "https://localhost:" + std::to_string(port) + "/dns-query",
                dot_trust(),
                {.prefer_http3 = true}
            );
            pace::dns::resolver resolver(io, settings);
            const auto handler = pace::http::make_handler(
                [](const pace::http::request& request)
                {
                    std::string name;
                    require(request.method == "POST", "DoH changed the request method on retry");
                    return pace::http::response{
                        .body = encrypted_answer(request.body, name),
                        .content_type = "application/dns-message"
                    };
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto first = co_await listener.accept();
                            std::vector<pace::quic::stream> controls;
                            for (;;)
                            {
                                auto stream = co_await first.accept_stream();
                                if (!stream.is_unidirectional())
                                {
                                    stream.reset(pace::http3::wire::request_rejected);
                                    break;
                                }
                                controls.push_back(std::move(stream));
                            }
                            auto next = co_await listener.accept();
                            co_await pace::http3::serve_connection(std::move(next), handler);
                        }
                    );
                    co_await check_encrypted_answer(resolver, "retry.pace.test.");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_DOQ
namespace
{
pace::task<void> serve_doq(pace::quic::stream& stream, bool bad_id, unsigned& early, bool finish = true)
{
    const auto prefix = text_of(co_await pace::read_exact(stream, 2));
    const auto query = text_of(co_await pace::read_exact(stream, get16(prefix, 0)));
    std::array<std::byte, 1> extra{};
    require(co_await stream.read_some(extra) == 0, "DoQ did not finish its query stream");
    std::string name;
    auto response = encrypted_answer(query, name);
    if (stream.received_early_data())
    {
        ++early;
    }
    if (bad_id)
    {
        response[1] = 1;
    }
    std::string frame;
    put16(frame, static_cast<unsigned>(response.size()));
    frame += response;
    co_await stream.write_all(pace::as_bytes(frame));
    if (finish)
    {
        stream.finish_write();
    }
    if (!bad_id)
    {
        co_await stream.drain();
    }
}
} // namespace

TEST_CASE("DoQ multiplexes queries, renews idle connections and distinguishes malformed replies from resets")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = dot_identity();
            identity.alpn = {"doq"};
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            pace::dns::resolver_options settings;
            settings.tries = 1;
            settings.tcp_idle_timeout = 60ms;
            settings.servers = {"127.0.0.1:" + std::to_string(listener.local_endpoint().port)};
            settings.upstream = pace::dns::dns_over_quic("localhost", dot_trust());
            pace::dns::resolver resolver(io, settings);
            unsigned early = 0;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(4s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await listener.accept();
                            // Both queries must arrive on the first connection before either is answered.
                            auto first = co_await connection.accept_stream();
                            auto second = co_await connection.accept_stream();
                            auto sending = group.spawn(serve_doq(second, false, early));
                            co_await serve_doq(first, false, early);
                            co_await std::move(sending);
                            auto next = co_await listener.accept();
                            auto invalid = co_await next.accept_stream();
                            co_await serve_doq(invalid, true, early);
                            auto reset_peer = co_await listener.accept();
                            auto reset_stream = co_await reset_peer.accept_stream();
                            std::array<std::byte, 1024> scratch{};
                            while (co_await reset_stream.read_some(scratch))
                            {
                                // Wait for the query FIN so the reset affects only the response.
                            }
                            reset_stream.reset(1);
                            // Retain the connection while the client consumes the invalid response.
                            co_await pace::sleep_for(1s);
                        }
                    );
                    auto first = group.spawn(check_encrypted_answer(resolver, "first.pace.test."));
                    co_await check_encrypted_answer(resolver, "second.pace.test.");
                    co_await std::move(first);
                    co_await pace::sleep_for(100ms);
                    const auto rejected = [&](std::string name, std::error_code expected) -> pace::task<void>
                    {
                        try
                        {
                            (void)co_await resolver.query(std::move(name), pace::dns::record_type::a);
                            throw std::runtime_error("DoQ accepted an invalid reply");
                        }
                        catch (const std::system_error& error)
                        {
                            require(
                                error.code() == expected,
                                "DoQ returned the wrong error: " + error.code().message()
                            );
                        }
                    };
                    co_await rejected("wrong-id.pace.test.", {10, pace::dns::error_category()});
                    co_await rejected("reset.pace.test.", std::make_error_code(std::errc::connection_reset));
                    require(early == 0, "DoQ sent unconfigured early data");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("DoQ accepts a complete reply without FIN and replaces the connection")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = dot_identity();
            identity.alpn = {"doq"};
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            pace::dns::resolver_options settings;
            settings.tries = 1;
            settings.timeout = 500ms;
            settings.servers = {"127.0.0.1:" + std::to_string(listener.local_endpoint().port)};
            settings.upstream = pace::dns::dns_over_quic("localhost", dot_trust());
            pace::dns::resolver resolver(io, settings);
            unsigned early = 0;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto first = co_await listener.accept();
                            auto delayed = co_await first.accept_stream();
                            co_await serve_doq(delayed, false, early, false);
                            auto next = co_await listener.accept();
                            auto ready = co_await next.accept_stream();
                            co_await serve_doq(ready, false, early);
                        }
                    );
                    co_await check_encrypted_answer(resolver, "without-fin.pace.test.");
                    co_await check_encrypted_answer(resolver, "new-peer.pace.test.");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("DoQ retries another server after the first peer closes while stream credit is unavailable")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = dot_identity();
            identity.alpn = {"doq"};
            auto first = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            pace::quic::detail::driver::limit_initial_streams(first, 0, 64);
            auto second = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            pace::dns::resolver_options settings;
            settings.tries = 1;
            settings.servers = {
                "127.0.0.1:" + std::to_string(first.local_endpoint().port),
                "127.0.0.1:" + std::to_string(second.local_endpoint().port)
            };
            settings.upstream = pace::dns::dns_over_quic("localhost", dot_trust());
            pace::dns::resolver resolver(io, settings);
            bool closed = false;
            unsigned early = 0;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await first.accept();
                            co_await pace::sleep_for(50ms);
                            closed = true;
                            connection.close();
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await second.accept();
                            auto query = co_await connection.accept_stream();
                            co_await serve_doq(query, false, early);
                        }
                    );
                    co_await check_encrypted_answer(resolver, "second-server.pace.test.");
                    require(closed, "did not exercise the peer close");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("DoQ sends 0-RTT only for an explicitly enabled replay-safe query")
{
    for (bool allow : {false, true})
    {
        pace::run(
            [allow]() -> pace::task<void>
            {
                auto& io = pace::this_context();
                auto identity = dot_identity();
                auto trust = dot_trust();
                identity.alpn = {"doq"};
                identity.tickets = std::make_shared<pace::tls::ticket_keys>();
                identity.max_early_data = trust.max_early_data = 2048;
                auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
                pace::dns::resolver_options settings;
                settings.tries = 1;
                settings.tcp_idle_timeout = 120ms;
                settings.servers = {"127.0.0.1:" + std::to_string(listener.local_endpoint().port)};
                unsigned tickets = 0, early = 0;
                trust.on_ticket = [&](auto) { ++tickets; };
                settings.upstream = pace::dns::dns_over_quic("localhost", trust, {.allow_early_data = allow});
                pace::dns::resolver resolver(io, settings);
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(4s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            {
                                for (int i = 0; i < (allow ? 3 : 2); ++i)
                                {
                                    auto connection = co_await listener.accept();
                                    auto stream = co_await connection.accept_stream();
                                    co_await serve_doq(stream, false, early);
                                }
                            }
                        );
                        co_await check_encrypted_answer(resolver, "initial.pace.test.");
                        co_await pace::sleep_for(160ms);
                        require(tickets != 0, "DoQ TLS ticket not received");
                        co_await check_encrypted_answer(resolver, "resumed.pace.test.");
                        require(early == static_cast<unsigned>(allow), "DoQ ignored its early data policy");
                        if (allow)
                        {
                            co_await pace::sleep_for(160ms);
                            require(tickets >= 2, "DoQ did not receive a ticket for the metaquery test");
                            constexpr auto any = static_cast<pace::dns::record_type>(255);
                            const auto query = pace::dns::wire::encode("meta.pace.test.", any, false);
                            const auto reply = co_await resolver.exchange(pace::as_bytes(query.packet));
                            require(early == 1, "DoQ used 0-RTT for a metaquery");
                            const auto message = pace::dns::wire::decode(pace::as_string_view(reply));
                            require(
                                message.id == query.id && message.type == any && message.records.size() == 1,
                                "DoQ returned a mismatched metaquery reply"
                            );
                            const auto* address = message.records.front().as_address();
                            require(address && *address == "192.0.2.42", "DoQ lost the metaquery answer");
                        }
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif

#if defined(PACE_HAS_DOH) || defined(PACE_HAS_DOQ)
TEST_CASE("Opportunistic encrypted DNS reserves time for plaintext fallback")
{
    for (bool over_quic : {false, true})
    {
#ifndef PACE_HAS_DOQ
        if (over_quic)
        {
            continue;
        }
#endif
#if !defined(PACE_HAS_DOH) || !defined(PACE_HAS_HTTP2) || !defined(PACE_HAS_TLS)
        if (!over_quic)
        {
            continue;
        }
#endif
        pace::run(
            [over_quic]() -> pace::task<void>
            {
                auto udp = pace::udp::bind({"127.0.0.1", 0});
                auto dropped = pace::udp::bind({"127.0.0.1", 0});
                // Keep the encrypted port open and silent, also on TCP for DoH.
                auto tcp = pace::tcp::listen({"127.0.0.1", 0});
                const auto fallback = udp.local_endpoint().port;
                pace::dns::resolver_options settings;
                settings.tries = 1;
                settings.timeout = 800ms;
#ifdef PACE_HAS_DOQ
                if (over_quic)
                {
                    settings.servers = {"127.0.0.1:" + std::to_string(dropped.local_endpoint().port)};
                    settings.upstream = pace::dns::dns_over_quic(
                        "localhost",
                        dot_trust(),
                        {.profile = pace::dns::privacy_profile::opportunistic, .plaintext_port = fallback}
                    );
                }
#endif
#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
                if (!over_quic)
                {
                    const auto uri = "https://localhost:" + std::to_string(tcp.local_endpoint().port) + "/dns-query";
                    settings.servers = {"127.0.0.1"};
                    settings.upstream = pace::dns::dns_over_https(
                        uri,
                        dot_trust(),
                        {.profile = pace::dns::privacy_profile::opportunistic,
                         .plaintext_port = fallback,
                         .prefer_http3 = false}
                    );
                }
#endif
                pace::dns::resolver resolver(pace::this_context(), settings);
                unsigned queries = 0;
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(2s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(nameserver(udp, queries));
                        co_await check_encrypted_answer(resolver, "address.pace.test.");
                        require(queries == 1, "opportunistic DNS did not fall back to plaintext once");
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif
