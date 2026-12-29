// DNS through application-supplied transports, raw message exchange and the TTL of resolve().
#include <pace/dns/resolver.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/datagram_transport.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/runtime/this_context.hpp>
#ifdef PACE_HAS_DNS_ENCRYPTED
#include <pace/dns/encrypted.hpp>
#include <pace/tls/stream.hpp>
#endif
#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP2)
#include <pace/http/router.hpp>
#include <pace/http2.hpp>
#endif
#ifdef PACE_HAS_DOQ
#include <pace/quic.hpp>
#endif
#include "nameservers.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using pace::test::require;

unsigned get16(std::string_view data, std::size_t offset)
{
    return static_cast<unsigned char>(data[offset]) * 256u + static_cast<unsigned char>(data[offset + 1]);
}

void put16(std::string& data, unsigned value)
{
    data += static_cast<char>(value >> 8);
    data += static_cast<char>(value);
}

void put32(std::string& data, std::uint32_t value)
{
    put16(data, value >> 16);
    put16(data, value & 0xffff);
}

std::string wire_name(std::string_view name)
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

struct question
{
    std::string name; // Lower case, without the final dot.
    unsigned type = 0;
    std::size_t end = 0; // Offset after QCLASS.
};

question parse_question(std::string_view query)
{
    require(query.size() >= 17 && get16(query, 4) == 1, "invalid test DNS question");
    question q;
    std::size_t offset = 12;
    while (query.at(offset) != '\0')
    {
        const auto length = static_cast<unsigned char>(query[offset++]);
        if (!q.name.empty())
        {
            q.name += '.';
        }
        for (unsigned i = 0; i < length; ++i)
        {
            char c = query.at(offset++);
            q.name += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
        }
    }
    ++offset;
    q.type = get16(query, offset);
    q.end = offset + 4;
    return q;
}

// A reply header echoing the query's ID and question.
std::string reply_head(std::string_view query, unsigned flags, unsigned answers, unsigned authorities = 0)
{
    const auto q = parse_question(query);
    std::string reply(query.substr(0, 2));
    put16(reply, flags);
    put16(reply, 1);
    put16(reply, answers);
    put16(reply, authorities);
    put16(reply, 0);
    reply.append(query.substr(12, q.end - 12));
    return reply;
}

void add_record(std::string& reply, std::string_view owner, unsigned type, std::uint32_t ttl, std::string_view data)
{
    reply += owner;
    put16(reply, type);
    put16(reply, 1);
    put32(reply, ttl);
    put16(reply, static_cast<unsigned>(data.size()));
    reply += data;
}

const std::string_view ipv4_data("\xc0\x00\x02\x2a", 4);
const std::string_view ipv6_data("\x20\x01\x0d\xb8\0\0\0\0\0\0\0\0\0\0\0\x2a", 16);

// address.pace.test: A 192.0.2.42 (TTL 60) and AAAA 2001:db8::2a (TTL 20). alias.pace.test: a CNAME (TTL 30) to it.
// tcp.pace.test: truncated over UDP. missing.pace.test: NXDOMAIN. servfail.pace.test: SERVFAIL.
std::string standard_reply(std::string_view query, bool stream)
{
    const auto q = parse_question(query);
    if (q.name == "missing.pace.test")
    {
        return reply_head(query, 0x8183, 0);
    }
    if (q.name == "servfail.pace.test")
    {
        return reply_head(query, 0x8182, 0);
    }
    if (q.name == "tcp.pace.test" && !stream)
    {
        return reply_head(query, 0x8380, 0);
    }
    const bool alias = q.name == "alias.pace.test";
    const bool address = q.type == 1 || q.type == 28;
    auto reply = reply_head(query, 0x8180, (alias ? 1 : 0) + (address ? 1 : 0));
    const std::string owner("\xc0\x0c", 2);
    std::string target = owner;
    if (alias)
    {
        const auto canonical = wire_name("address.pace.test");
        add_record(reply, owner, 5, 30, canonical);
        target = canonical;
    }
    if (q.type == 1)
    {
        add_record(reply, target, 1, 60, ipv4_data);
    }
    else if (q.type == 28)
    {
        add_record(reply, target, 28, 20, ipv6_data);
    }
    return reply;
}

using responder = std::function<std::optional<std::string>(std::string_view query, bool stream)>;

pace::task<void> serve_udp(pace::udp::socket& socket, responder respond, unsigned& queries)
{
    std::array<std::byte, 4096> buffer{};
    for (;;)
    {
        const auto packet = co_await socket.receive_from(buffer);
        ++queries;
        const auto query = pace::as_string_view(std::span<const std::byte>(buffer).first(packet.size));
        if (const auto reply = respond(query, false))
        {
            co_await socket.send_to(pace::as_bytes(*reply), packet.sender);
        }
    }
}

template <class Stream>
pace::task<void> serve_frames(Stream& stream, const responder& respond, unsigned& queries)
{
    for (;;)
    {
        std::array<std::byte, 2> prefix{};
        if (co_await stream.read_some(std::span(prefix).first(1)) == 0)
        {
            co_return;
        }
        co_await pace::read_exact(stream, std::span(prefix).subspan(1));
        const auto size = static_cast<std::size_t>(prefix[0]) * 256u + static_cast<std::size_t>(prefix[1]);
        const auto body = co_await pace::read_exact(stream, size);
        ++queries;
        const auto reply = respond(pace::as_string_view(body), true);
        if (!reply)
        {
            co_return;
        }
        std::string frame;
        put16(frame, static_cast<unsigned>(reply->size()));
        frame += *reply;
        co_await stream.write_all(pace::as_bytes(frame));
    }
}

pace::task<void> serve_tcp(pace::task_group& group, pace::tcp::listener& listener, responder respond, unsigned& queries)
{
    for (;;)
    {
        auto stream = std::make_shared<pace::tcp::stream>(co_await listener.accept());
        (void)group.spawn(
            [stream, respond, &queries]() -> pace::task<void>
            {
                try
                {
                    co_await serve_frames(*stream, respond, queries);
                }
                catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the client closed the stream
                {
                }
            }
        );
    }
}

std::string endpoint_text(std::uint16_t port)
{
    return "127.0.0.1:" + std::to_string(port);
}

// Counts what the application's transport opened.
struct route_counters
{
    unsigned datagrams = 0;
    unsigned streams = 0;
};

pace::dns::custom_transport counted_route(route_counters& count, bool datagrams = true, bool streams = true)
{
    pace::dns::custom_transport via;
    if (datagrams)
    {
        via.open_datagram =
            [&count](const pace::udp::endpoint& server) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
        {
            require(server.address == "127.0.0.1", "custom datagram path received an unexpected server");
            ++count.datagrams;
            co_return pace::udp::bind(pace::this_context(), {"127.0.0.1", 0});
        };
    }
    if (streams)
    {
        via.open_stream = [&count](const pace::tcp::endpoint& server) -> pace::task<pace::any_stream>
        {
            ++count.streams;
            pace::client_options options;
            options.context = &pace::this_context();
            co_return co_await pace::tcp::connect(server, std::move(options));
        };
    }
    return via;
}

std::vector<std::byte> bytes_of(std::string_view text)
{
    const auto bytes = pace::as_bytes(text);
    return {bytes.begin(), bytes.end()};
}

// A CAA query with EDNS (UDP size 1232, DO bit) carrying a COOKIE option.
std::string caa_query(std::uint16_t id, std::string_view name = "pace.test")
{
    std::string query;
    put16(query, id);
    put16(query, 0x0120); // RD and AD
    put16(query, 1);
    put16(query, 0);
    put16(query, 0);
    put16(query, 1);
    query += wire_name(name);
    put16(query, 257);
    put16(query, 1);
    query += '\0';
    put16(query, 41);
    put16(query, 1232);
    put32(query, 0x8000); // DO
    put16(query, 12);
    put16(query, 10);
    put16(query, 8);
    query.append("\x01\x02\x03\x04\x05\x06\x07\x08", 8);
    return query;
}

std::string caa_reply(std::string_view query)
{
    auto reply = reply_head(query, 0x81a0, 1);
    add_record(reply, std::string_view("\xc0\x0c", 2), 257, 300, std::string_view("\0\x05issueca.test", 14));
    return reply;
}

template <class Work>
pace::task<std::error_code> failure_of(Work work)
{
    try
    {
        co_await work();
    }
    catch (const std::system_error& error)
    {
        co_return error.code();
    }
    co_return std::error_code{};
}
} // namespace

TEST_CASE("Plain DNS runs through an application's datagram path and retries truncation over its stream")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto [listener, udp] = pace::test::bind_nameservers(io);
            const auto port = udp.local_endpoint().port;
            unsigned udp_queries = 0, tcp_queries = 0;
            route_counters count;
            pace::dns::resolver_options settings{
                .servers = {endpoint_text(port)},
                .upstream = pace::dns::custom_dns_transport(counted_route(count)),
                .timeout = 2s,
                .tries = 1
            };
            pace::dns::resolver resolver(io, settings);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, udp_queries));
                    (void)group.spawn(serve_tcp(group, listener, standard_reply, tcp_queries));
                    const auto address = co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4);
                    require(
                        address.addresses.size() == 1 && address.addresses.front().text == "192.0.2.42",
                        "custom datagram path lost the answer"
                    );
                    require(count.datagrams == 1 && count.streams == 0 && udp_queries == 1, "datagram path unused");

                    const auto truncated = co_await resolver.query("tcp.pace.test.", pace::dns::record_type::a);
                    require(truncated.records.size() == 1, "TCP retry lost the answer");
                    require(count.datagrams == 2 && count.streams == 1 && tcp_queries == 1, "TCP retry unused");
                    // The idle stream is reused for the next truncated reply.
                    (void)co_await resolver.query("tcp.pace.test.", pace::dns::record_type::aaaa);
                    require(count.datagrams == 3 && count.streams == 1 && tcp_queries == 2, "idle stream not reused");

                    // TCP only: every query goes through open_stream.
                    auto tcp_only = settings;
                    tcp_only.plaintext = pace::dns::plaintext_transport::tcp;
                    tcp_only.max_ttl = 0s;
                    pace::dns::resolver streams(io, tcp_only);
                    (void)co_await streams.query("address.pace.test.", pace::dns::record_type::a);
                    require(count.datagrams == 3 && tcp_queries == 3, "TCP-only custom resolver used datagrams");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("A custom transport without a stream cannot complete a truncated lookup")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(udp.local_endpoint().port)},
                 .upstream = pace::dns::custom_dns_transport(counted_route(count, true, false)),
                 .timeout = 2s,
                 .tries = 1}
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, queries));
                    const auto error = co_await failure_of(
                        [&]() -> pace::task<void>
                        { (void)co_await resolver.query("tcp.pace.test.", pace::dns::record_type::a); }
                    );
                    require(error == pace::dns::errc::bad_response, "a truncated reply was used as an answer");
                    // exchange() returns the truncated reply to its caller.
                    std::string query;
                    put16(query, 0x4242);
                    put16(query, 0x0100);
                    put16(query, 1);
                    put16(query, 0);
                    put16(query, 0);
                    put16(query, 0);
                    query += wire_name("tcp.pace.test");
                    put16(query, 1);
                    put16(query, 1);
                    const auto request = bytes_of(query);
                    const auto reply = co_await resolver.exchange(request);
                    const auto text = pace::as_string_view(reply);
                    require(get16(text, 0) == 0x4242 && (get16(text, 2) & 0x0200), "exchange lost the truncated reply");
                    require(count.streams == 0, "no stream was configured");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Custom transport options are validated")
{
    pace::io_context io;
    CHECK_THROWS_AS((void)pace::dns::custom_dns_transport({}), std::invalid_argument);
    route_counters count;
    pace::dns::resolver_options settings{
        .servers = {"127.0.0.1:5353"},
        .upstream = pace::dns::custom_dns_transport(counted_route(count, true, false)),
        .plaintext = pace::dns::plaintext_transport::tcp
    };
    CHECK_THROWS_AS(pace::dns::resolver(io, settings), std::invalid_argument);
    settings.plaintext = pace::dns::plaintext_transport::udp_with_tcp_fallback;
    CHECK_NOTHROW(pace::dns::resolver(io, settings));
    // Port 53 is fine for a plaintext upstream.
    settings.servers = {"127.0.0.1"};
    CHECK_NOTHROW(pace::dns::resolver(io, settings));
#ifdef PACE_HAS_DNS_ENCRYPTED
    CHECK_THROWS_AS(
        (void)pace::dns::dns_over_tls("localhost", {}, {.via = counted_route(count, true, false)}),
        std::invalid_argument
    );
#endif
#ifdef PACE_HAS_DOQ
    CHECK_THROWS_AS(
        (void)pace::dns::dns_over_quic("localhost", {}, {.via = counted_route(count, false, true)}),
        std::invalid_argument
    );
#endif
#ifdef PACE_HAS_DOH
    CHECK_THROWS_AS(
        (void)pace::dns::dns_over_https("https://localhost/dns-query", {}, {.via = counted_route(count, true, false)}),
        std::invalid_argument
    );
#endif
}

TEST_CASE("exchange forwards any query type with EDNS unchanged and returns the reply as it arrived")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            std::string received, sent;
            const responder respond = [&](std::string_view query, bool) -> std::optional<std::string>
            {
                received = std::string(query);
                const auto q = parse_question(query);
                if (q.name == "pace.test")
                {
                    sent = caa_reply(query);
                }
                else if (q.name == "wrong.pace.test")
                {
                    // Answers another question with the right ID.
                    const auto other = caa_query(static_cast<std::uint16_t>(get16(query, 0)), "other.pace.test");
                    sent = caa_reply(other);
                }
                else
                {
                    sent = standard_reply(query, false);
                }
                return sent;
            };
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(udp.local_endpoint().port)},
                 .upstream = pace::dns::custom_dns_transport(counted_route(count)),
                 .timeout = 300ms,
                 .tries = 1}
            );
            pace::dns::resolver direct(
                io,
                {.servers = {endpoint_text(udp.local_endpoint().port)}, .timeout = 300ms, .tries = 1}
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, respond, queries));
                    for (auto* lookup : {&resolver, &direct})
                    {
                        const auto query = caa_query(0x1234);
                        const auto request = bytes_of(query);
                        const auto reply = co_await lookup->exchange(request);
                        // The query arrives as given apart from its ID, which the reply carries back.
                        require(received.size() == query.size(), "exchange changed the query size");
                        require(received.substr(2) == query.substr(2), "exchange changed the query");
                        require(
                            pace::as_string_view(reply).substr(2) == std::string_view(sent).substr(2),
                            "exchange changed the reply"
                        );
                        require(get16(pace::as_string_view(reply), 0) == 0x1234, "exchange did not restore the ID");
                    }
                    require(count.datagrams == 1, "exchange bypassed the custom transport");

                    // NXDOMAIN and SERVFAIL come back as they are; a lookup never caches exchange().
                    for (const auto* name : {"missing.pace.test", "servfail.pace.test"})
                    {
                        std::string query;
                        put16(query, 7);
                        put16(query, 0x0100);
                        put16(query, 1);
                        put16(query, 0);
                        put16(query, 0);
                        put16(query, 0);
                        query += wire_name(name);
                        put16(query, 2); // NS
                        put16(query, 1);
                        const auto request = bytes_of(query);
                        const auto reply = co_await resolver.exchange(request);
                        require(
                            pace::as_string_view(reply).substr(2) == std::string_view(sent).substr(2),
                            "exchange altered an error reply"
                        );
                    }

                    // A reply to another question is ignored, so the attempt times out.
                    const auto wrong = caa_query(9, "wrong.pace.test");
                    const auto wrong_request = bytes_of(wrong);
                    const auto error = co_await failure_of(
                        [&]() -> pace::task<void> { (void)co_await resolver.exchange(wrong_request); }
                    );
                    require(error == std::errc::timed_out, "exchange accepted a reply to another question");

                    // Not a single IN query.
                    auto response = caa_query(1);
                    response[2] = static_cast<char>(0x81);
                    auto two_questions = caa_query(1);
                    two_questions[5] = 2;
                    auto chaos = caa_query(1);
                    chaos[12 + wire_name("pace.test").size() + 3] = 3;
                    const std::vector<std::string>
                        invalid_queries{response, two_questions, chaos, caa_query(1).substr(0, 20)};
                    for (const auto& invalid : invalid_queries)
                    {
                        const auto request = bytes_of(invalid);
                        bool rejected = false;
                        try
                        {
                            (void)co_await resolver.exchange(request);
                        }
                        catch (const std::invalid_argument&)
                        {
                            rejected = true;
                        }
                        require(rejected, "exchange accepted an invalid query");
                    }
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("exchange retries a truncated reply over TCP and rejects a mismatched stream reply")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto [listener, udp] = pace::test::bind_nameservers(io);
            const auto port = udp.local_endpoint().port;
            unsigned udp_queries = 0, tcp_queries = 0;
            std::string tcp_reply;
            const responder respond = [&](std::string_view query, bool stream) -> std::optional<std::string>
            {
                if (!stream)
                {
                    return reply_head(query, 0x8380, 0); // Truncated.
                }
                if (parse_question(query).name == "wrong.pace.test")
                {
                    auto reply = caa_reply(query);
                    reply[1] = static_cast<char>(reply[1] ^ 1);
                    return reply;
                }
                tcp_reply = caa_reply(query);
                return tcp_reply;
            };
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(port)},
                 .upstream = pace::dns::custom_dns_transport(counted_route(count)),
                 .timeout = 2s,
                 .tries = 1}
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, respond, udp_queries));
                    (void)group.spawn(serve_tcp(group, listener, respond, tcp_queries));
                    const auto query = caa_query(0xbeef);
                    const auto request = bytes_of(query);
                    const auto reply = co_await resolver.exchange(request);
                    require(udp_queries == 1 && tcp_queries == 1 && count.streams == 1, "no TCP retry");
                    require(
                        pace::as_string_view(reply).substr(2) == std::string_view(tcp_reply).substr(2)
                            && get16(pace::as_string_view(reply), 0) == 0xbeef,
                        "exchange changed the TCP reply"
                    );
                    const auto wrong = caa_query(1, "wrong.pace.test");
                    const auto wrong_request = bytes_of(wrong);
                    const auto error = co_await failure_of(
                        [&]() -> pace::task<void> { (void)co_await resolver.exchange(wrong_request); }
                    );
                    require(error == pace::dns::errc::bad_response, "exchange accepted a reply with another ID");
                    group.cancel();
                }
            );
        }
    );
}

namespace
{
// A datagram path whose receive ignores task cancellation and ends only on close().
class deaf_path
{
public:
    explicit deaf_path(pace::io_context& io)
        : io_(&io)
        , closed_(std::make_shared<pace::channel<bool>>(io, 1))
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, pace::udp::endpoint)
    {
        co_return bytes.size();
    }

    pace::task<pace::received_datagram<pace::udp::endpoint>> receive_from(std::span<std::byte>)
    {
        (void)co_await pace::shield(wait(closed_));
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }

    void close() noexcept
    {
        closed_->close();
    }

    [[nodiscard]] pace::io_context& context() const noexcept
    {
        return *io_;
    }

private:
    static pace::task<std::optional<bool>> wait(std::shared_ptr<pace::channel<bool>> closed)
    {
        co_return co_await closed->receive();
    }

    pace::io_context* io_;
    std::shared_ptr<pace::channel<bool>> closed_;
};
} // namespace

TEST_CASE("A custom path that ignores cancellation is closed at the deadline and on cancel()")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            unsigned opened = 0;
            pace::dns::custom_transport via;
            via.open_datagram =
                [&](const pace::udp::endpoint&) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
            {
                ++opened;
                co_return deaf_path(pace::this_context());
            };
            pace::dns::resolver resolver(
                io,
                {.servers = {"127.0.0.1:5353"},
                 .upstream = pace::dns::custom_dns_transport(std::move(via)),
                 .timeout = 200ms,
                 .tries = 1}
            );
            const auto start = std::chrono::steady_clock::now();
            const auto expired = co_await failure_of(
                [&]() -> pace::task<void>
                { (void)co_await resolver.query("silent.pace.test.", pace::dns::record_type::a); }
            );
            require(expired == std::errc::timed_out, "a deaf custom path did not time out");
            require(std::chrono::steady_clock::now() - start < 2s, "the deadline did not close the path");

            const auto cancelled = co_await failure_of(
                [&]() -> pace::task<void>
                {
                    co_await pace::with_task_group(
                        [&](pace::task_group& group) -> pace::task<void>
                        {
                            auto lookup = group.spawn(
                                [&]() -> pace::task<void>
                                { (void)co_await resolver.resolve("silent.pace.test", pace::dns::family::ipv4); }
                            );
                            while (opened < 2)
                            {
                                co_await io.yield();
                            }
                            resolver.cancel();
                            co_await std::move(lookup);
                        }
                    );
                }
            );
            require(cancelled == std::errc::operation_canceled, "cancel() did not end a deaf custom lookup");
        }
    );
}

TEST_CASE("DNS opaque answers survive alias chasing and cache hits, and query rejects meta types locally")
{
    pace::run(
        []() -> pace::task<void>
        {
            using namespace pace::dns;
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            resolver_options settings{.servers = {endpoint_text(udp.local_endpoint().port)}, .timeout = 2s, .tries = 1};
            settings.shared_cache.emplace(io);
            constexpr auto opaque = static_cast<record_type>(65280);
            const std::string_view payload("\xc0\x0c\0\xff", 4);
            const responder respond = [&](std::string_view query, bool)
            {
                const auto q = parse_question(query);
                if (q.type == 257)
                {
                    return caa_reply(query);
                }
                auto reply = reply_head(query, 0x8180, 3);
                const auto terminal = wire_name("zone.pace.test");
                add_record(reply, "\xc0\x0c", 5, 30, terminal);
                add_record(reply, terminal, q.type, 90, payload);
                add_record(reply, terminal, q.type, 90, "");
                return reply;
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, respond, queries));
                    resolver lookup(io, settings);
                    for (const auto code : {0, 41, 249, 250, 251, 252, 253, 254, 255, 65535})
                    {
                        bool rejected = false;
                        try
                        {
                            (void)co_await lookup.query("alias.pace.test.", static_cast<record_type>(code));
                        }
                        catch (const std::invalid_argument&)
                        {
                            rejected = true;
                        }
                        require(rejected, "typed query accepted a reserved or meta type");
                    }
                    require(queries == 0, "an invalid question reached the server");
                    for (const bool cached : {false, true})
                    {
                        resolver reader(io, settings);
                        const auto result =
                            co_await reader.query(cached ? "ALIAS.PACE.TEST." : "alias.pace.test.", opaque);
                        require(queries == 1 && result.records.size() == 2, "opaque record cache miss");
                        require(result.canonical_name == "zone.pace.test", "lost the CNAME target");
                        const auto& rr = result.records.front();
                        require(
                            rr.type == opaque && rr.owner == result.canonical_name,
                            "lost the terminal type or owner"
                        );
                        require(
                            cached ? rr.ttl > 0s && rr.ttl <= 30s : rr.ttl == 90s,
                            "incorrect opaque record lifetime"
                        );
                        const auto* raw = rr.as_raw();
                        require(raw && pace::as_string_view(*raw) == payload, "opaque RDATA changed");
                        const auto* empty = result.records.back().as_raw();
                        require(empty && empty->empty(), "lost zero-length RDATA");
                    }
                    const auto typed = co_await lookup.query("alias.pace.test.", record_type::caa);
                    require(queries == 2 && typed.records.size() == 1, "opaque cache entry hid CAA");
                    const auto* caa = typed.records.front().as_caa();
                    require(caa && caa->tag == "issue" && pace::as_string_view(caa->value) == "ca.test", "CAA RDATA");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("resolve() reports the smallest TTL of the answer and its CNAME chain, aged by the cache")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            pace::dns::resolver_options settings{
                .servers = {endpoint_text(udp.local_endpoint().port)},
                .timeout = 2s,
                .tries = 1
            };
            settings.shared_cache.emplace(io);
            pace::dns::resolver resolver(io, settings);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(8s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, queries));
                    using pace::dns::family;
                    const auto ipv4 = co_await resolver.resolve("address.pace.test", family::ipv4);
                    require(ipv4.ttl == 60s, "A TTL");
                    const auto both = co_await resolver.resolve("address.pace.test", family::any);
                    require(both.addresses.size() == 2 && both.ttl == 20s, "the smaller family TTL");
                    const auto alias = co_await resolver.resolve("alias.pace.test", family::ipv4);
                    require(alias.canonical_name == "address.pace.test" && alias.ttl == 30s, "CNAME TTL");
                    const auto numeric = co_await resolver.resolve("127.0.0.1");
                    const auto local = co_await resolver.resolve("localhost", family::ipv4);
                    require(numeric.ttl == 0s && local.ttl == 0s, "local results have no TTL");
                    const auto sent = queries;
                    co_await pace::sleep_for(1100ms);
                    const auto aged = co_await resolver.resolve("alias.pace.test", family::ipv4);
                    require(queries == sent, "the cached alias was queried again");
                    require(aged.ttl >= 27s && aged.ttl <= 29s, "the cache did not age the CNAME TTL");
                    const auto aged_ipv4 = co_await resolver.resolve("address.pace.test", family::ipv4);
                    require(aged_ipv4.ttl >= 57s && aged_ipv4.ttl <= 59s, "the cache did not age the A TTL");
                    // A shorter cache cap bounds the TTL of a cache hit.
                    auto capped = settings;
                    capped.max_ttl = 10s;
                    pace::dns::resolver short_lived(io, capped);
                    const auto bounded = co_await short_lived.resolve("address.pace.test", family::ipv4);
                    require(queries == sent && bounded.ttl <= 10s, "max_ttl did not bound a cached TTL");
                    group.cancel();
                }
            );
        }
    );
}

namespace
{
std::string plain_query(std::uint16_t id, std::string_view name, unsigned type)
{
    std::string query;
    put16(query, id);
    put16(query, 0x0100);
    put16(query, 1);
    put16(query, 0);
    put16(query, 0);
    put16(query, 0);
    query += wire_name(name);
    put16(query, type);
    put16(query, 1);
    return query;
}

// An HTTPS record whose compressed TargetName (RFC 9460 forbids compression) makes query() reject it.
std::string compressed_https_reply(std::string_view query)
{
    auto reply = reply_head(query, 0x8180, 1);
    std::string data;
    put16(data, 1);
    data.append("\xc0\x0c", 2);
    add_record(reply, std::string_view("\xc0\x0c", 2), 65, 300, data);
    return reply;
}

// A datagram path that answers each query itself with an empty reply reported as cut short by its buffer.
class clipping_path
{
public:
    explicit clipping_path(pace::io_context& io)
        : io_(&io)
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, pace::udp::endpoint peer)
    {
        const auto query = pace::as_string_view(bytes);
        reply_ = reply_head(query, 0x8180, 0);
        peer_ = std::move(peer);
        co_return bytes.size();
    }

    pace::task<pace::received_datagram<pace::udp::endpoint>> receive_from(std::span<std::byte> buffer)
    {
        require(buffer.size() >= reply_.size(), "small receive buffer");
        const auto bytes = pace::as_bytes(reply_);
        std::copy(bytes.begin(), bytes.end(), buffer.begin());
        co_return pace::received_datagram<pace::udp::endpoint>{reply_.size(), peer_, true};
    }

    void close() noexcept
    {
    }

    [[nodiscard]] pace::io_context& context() const noexcept
    {
        return *io_;
    }

private:
    pace::io_context* io_;
    std::string reply_;
    pace::udp::endpoint peer_{};
};
} // namespace

TEST_CASE("exchange passes on record data that lookups reject and matches a question-less FORMERR by ID")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            std::string sent;
            const responder respond = [&](std::string_view query, bool) -> std::optional<std::string>
            {
                if (parse_question(query).name == "formerr.pace.test")
                {
                    sent = std::string(query.substr(0, 2));
                    put16(sent, 0x8181);
                    sent.append(8, '\0');
                }
                else
                {
                    sent = compressed_https_reply(query);
                }
                return sent;
            };
            pace::dns::resolver_options settings{
                .servers = {endpoint_text(udp.local_endpoint().port)},
                .timeout = 2s,
                .tries = 1,
                .max_ttl = 0s
            };
            pace::dns::resolver resolver(io, settings);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, respond, queries));
                    const auto rejected = co_await failure_of(
                        [&]() -> pace::task<void>
                        { (void)co_await resolver.query("svc.pace.test.", pace::dns::record_type::https); }
                    );
                    require(rejected == pace::dns::errc::bad_response, "query() accepted a compressed HTTPS target");
                    const auto query = plain_query(0x2222, "svc.pace.test", 65);
                    const auto request = bytes_of(query);
                    const auto reply = co_await resolver.exchange(request);
                    require(
                        get16(pace::as_string_view(reply), 0) == 0x2222
                            && pace::as_string_view(reply).substr(2) == std::string_view(sent).substr(2),
                        "exchange rejected record data it only has to pass on"
                    );

                    const auto formerr_query = plain_query(0x3333, "formerr.pace.test", 1);
                    const auto formerr_request = bytes_of(formerr_query);
                    const auto formerr = co_await resolver.exchange(formerr_request);
                    require(
                        formerr.size() == 12 && get16(pace::as_string_view(formerr), 0) == 0x3333
                            && get16(pace::as_string_view(formerr), 2) == 0x8181,
                        "exchange lost a FORMERR without a question"
                    );

                    // Zone transfers answer with many messages and are refused before anything is sent.
                    const auto before = queries;
                    for (const unsigned type : {251u, 252u})
                    {
                        const auto transfer = plain_query(1, "pace.test", type);
                        const auto transfer_request = bytes_of(transfer);
                        bool refused = false;
                        try
                        {
                            (void)co_await resolver.exchange(transfer_request);
                        }
                        catch (const std::invalid_argument&)
                        {
                            refused = true;
                        }
                        require(refused, "exchange accepted a zone transfer");
                    }
                    require(queries == before, "a zone transfer reached the server");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("exchange marks a reply its custom datagram path cut short as truncated")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            pace::dns::custom_transport via;
            via.open_datagram =
                [](const pace::udp::endpoint&) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
            { co_return clipping_path(pace::this_context()); };
            pace::dns::resolver resolver(
                io,
                {.servers = {"127.0.0.1:5353"},
                 .upstream = pace::dns::custom_dns_transport(std::move(via)),
                 .timeout = 2s,
                 .tries = 1}
            );
            const auto query = plain_query(0x4444, "clipped.pace.test", 16);
            const auto request = bytes_of(query);
            const auto reply = co_await resolver.exchange(request);
            const auto text = pace::as_string_view(reply);
            require(get16(text, 0) == 0x4444 && (get16(text, 2) & 0x0200), "a clipped reply lacks the TC bit");
        }
    );
}

TEST_CASE("Cached answers do not keep a custom transport alive")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            pace::dns::cache shared(io);
            auto sentinel = std::make_shared<int>(0);
            const std::weak_ptr<int> watched = sentinel;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, queries));
                    {
                        pace::dns::custom_transport via;
                        via.open_datagram = [sentinel](
                                                const pace::udp::endpoint&
                                            ) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
                        { co_return pace::udp::bind(pace::this_context(), {"127.0.0.1", 0}); };
                        pace::dns::resolver_options settings{
                            .servers = {endpoint_text(udp.local_endpoint().port)},
                            .upstream = pace::dns::custom_dns_transport(std::move(via)),
                            .timeout = 2s,
                            .tries = 1
                        };
                        settings.shared_cache = shared;
                        pace::dns::resolver resolver(io, settings);
                        (void)co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4);
                        (void)co_await resolver.resolve("address.pace.test", pace::dns::family::ipv4);
                        require(queries == 1, "the answer was not cached");
                    }
                    sentinel.reset();
                    require(watched.expired(), "the cache kept the custom transport alive");
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_DNS_ENCRYPTED
namespace
{
std::string fixture(const char* name)
{
    std::ifstream input(pace::test::certificates() / name, std::ios::binary);
    require(input.good(), "missing certificate fixture");
    return {std::istreambuf_iterator<char>(input), {}};
}

pace::tls::config server_identity()
{
    const auto pem = fixture("localhost-key.pem");
    return {
        .identity = std::make_shared<pace::crypto::credentials>(
            pace::crypto::certificates_from_pem(fixture("localhost-chain.pem")),
            pace::as_bytes(pem)
        )
    };
}

pace::tls::config client_trust()
{
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(fixture("ca.pem")).at(0));
    return {.trust = std::move(trust)};
}

pace::task<void> check_address(pace::dns::resolver& resolver, std::string name)
{
    const auto answer = co_await resolver.query(std::move(name), pace::dns::record_type::a);
    require(
        answer.records.size() == 1 && *answer.records.front().as_address() == "192.0.2.42",
        "encrypted DNS through a custom transport lost the answer"
    );
}

pace::task<void> check_exchange(pace::dns::resolver& resolver)
{
    const auto query = caa_query(0x5150);
    const auto request = bytes_of(query);
    const auto reply = co_await resolver.exchange(request);
    const auto text = pace::as_string_view(reply);
    // The test peers answer with the query's ID; the CAA answer must arrive unchanged.
    const auto expected = caa_reply(query);
    require(get16(text, 0) == 0x5150 && text.substr(2) == std::string_view(expected).substr(2), "encrypted exchange");
}

// An encrypted query carries the caller's OPT record padded to a multiple of 128 bytes; answer as usual. DoH and DoQ
// also raise its UDP payload size.
std::optional<std::string> encrypted_reply(std::string_view query, bool raised_size)
{
    require(query.size() % 128 == 0, "encrypted DNS query without padding");
    const auto q = parse_question(query);
    if (q.type == 257)
    {
        // The application's COOKIE option survives, followed by padding.
        const std::string_view cookie("\x01\x02\x03\x04\x05\x06\x07\x08", 8);
        require(query.find(cookie) != std::string_view::npos, "encrypted exchange lost an EDNS option");
        require(get16(query, q.end + 3) == (raised_size ? 65535u : 1232u), "unexpected UDP payload size");
        return caa_reply(query);
    }
    return standard_reply(query, true);
}

std::optional<std::string> dot_reply(std::string_view query, bool)
{
    return encrypted_reply(query, false);
}
} // namespace

TEST_CASE("DNS over TLS runs over an application's stream")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            unsigned queries = 0;
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(listener.local_endpoint().port)},
                 .upstream = pace::dns::dns_over_tls("localhost", client_trust(), {.via = counted_route(count)}),
                 .timeout = 3s,
                 .tries = 1,
                 .max_ttl = 0s}
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(6s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream secure(co_await listener.accept(), server_identity());
                            co_await secure.handshake();
                            co_await serve_frames(secure, dot_reply, queries);
                        }
                    );
                    co_await check_address(resolver, "address.pace.test.");
                    co_await check_exchange(resolver);
                    require(count.streams == 1 && count.datagrams == 0 && queries == 2, "DoT bypassed open_stream");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Opportunistic DNS over TLS falls back to plaintext through the same custom transport")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            std::uint16_t closed_port = 0;
            {
                // Nothing listens on this port any more, so TLS cannot start.
                auto unused = pace::tcp::listen(io, {"127.0.0.1", 0});
                closed_port = unused.local_endpoint().port;
            }
            unsigned queries = 0;
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(closed_port)},
                 .upstream = pace::dns::dns_over_tls(
                     "localhost",
                     client_trust(),
                     {.profile = pace::dns::privacy_profile::opportunistic,
                      .plaintext_port = udp.local_endpoint().port,
                      .via = counted_route(count)}
                 ),
                 .timeout = 3s,
                 .tries = 1}
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(6s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, queries));
                    co_await check_address(resolver, "address.pace.test.");
                    require(count.streams == 1 && count.datagrams == 1 && queries == 1, "fallback bypassed the route");
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_DOH) && defined(PACE_HAS_HTTP2)
TEST_CASE("DNS over HTTPS runs HTTP/2 over an application's stream")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            const auto port = listener.local_endpoint().port;
            unsigned requests = 0;
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {"127.0.0.1"},
                 .upstream = pace::dns::dns_over_https(
                     "https://localhost:" + std::to_string(port) + "/dns-query",
                     client_trust(),
                     {.via = counted_route(count)}
                 ),
                 .timeout = 3s,
                 .tries = 1,
                 .max_ttl = 0s}
            );
            const auto handler = pace::http::make_handler(
                [&](const pace::http::request& request)
                {
                    ++requests;
                    return pace::http::response{
                        .body = encrypted_reply(request.body, true).value(),
                        .content_type = "application/dns-message"
                    };
                }
            );
            auto identity = server_identity();
            identity.alpn = {"h2"};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(6s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream secure(co_await listener.accept(), identity);
                            co_await secure.handshake();
                            co_await pace::http2::serve_connection(std::move(secure), handler);
                        }
                    );
                    co_await check_address(resolver, "address.pace.test.");
                    co_await check_exchange(resolver);
                    require(count.streams == 1 && count.datagrams == 0 && requests == 2, "DoH bypassed open_stream");
                    group.cancel();
                }
            );
        }
    );
}

namespace
{
// A TCP stream that declares it cannot read and write at once.
class serial_stream
{
public:
    explicit serial_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        return inner_.read_some(bytes);
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner_.write_all(bytes);
    }

    pace::task<void> shutdown_write()
    {
        return inner_.shutdown_write();
    }

    void close() noexcept
    {
        inner_.close();
    }

    [[nodiscard]] pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return false;
    }

private:
    pace::tcp::stream inner_;
};
} // namespace

TEST_CASE("DNS over HTTPS refuses a half-duplex custom stream without plaintext fallback")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            auto udp = pace::udp::bind(io, {"127.0.0.1", 0});
            unsigned plain = 0, opened = 0;
            pace::dns::custom_transport via;
            via.open_stream = [&](const pace::tcp::endpoint& server) -> pace::task<pace::any_stream>
            {
                ++opened;
                pace::client_options options;
                options.context = &pace::this_context();
                auto stream = co_await pace::tcp::connect(server, std::move(options));
                co_return serial_stream(std::move(stream));
            };
            const auto uri = "https://localhost:" + std::to_string(listener.local_endpoint().port) + "/dns-query";
            pace::dns::doh_options doh;
            doh.profile = pace::dns::privacy_profile::opportunistic;
            doh.plaintext_port = udp.local_endpoint().port;
            doh.via = std::move(via);
            pace::dns::resolver_options settings;
            settings.servers = {"127.0.0.1"};
            settings.upstream = pace::dns::dns_over_https(uri, client_trust(), std::move(doh));
            settings.timeout = 2s;
            settings.tries = 1;
            pace::dns::resolver resolver(io, settings);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_udp(udp, standard_reply, plain));
                    bool refused = false;
                    try
                    {
                        (void)co_await resolver.query("address.pace.test.", pace::dns::record_type::a);
                    }
                    catch (const std::invalid_argument&)
                    {
                        refused = true;
                    }
                    require(refused && opened == 1, "DoH accepted a half-duplex stream");
                    require(plain == 0, "a configuration error fell back to plaintext");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_DOQ
TEST_CASE("DNS over QUIC runs over an application's datagram path")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto identity = server_identity();
            identity.alpn = {"doq"};
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, identity);
            unsigned queries = 0;
            route_counters count;
            pace::dns::resolver resolver(
                io,
                {.servers = {endpoint_text(listener.local_endpoint().port)},
                 .upstream = pace::dns::dns_over_quic("localhost", client_trust(), {.via = counted_route(count)}),
                 .timeout = 3s,
                 .tries = 1,
                 .tcp_idle_timeout = 100ms,
                 .max_ttl = 0s}
            );
            const auto serve = [&](pace::quic::connection& connection) -> pace::task<void>
            {
                for (;;)
                {
                    auto stream = co_await connection.accept_stream();
                    const auto prefix = co_await pace::read_exact(stream, 2);
                    const auto size = static_cast<std::size_t>(prefix[0]) * 256u + static_cast<std::size_t>(prefix[1]);
                    const auto query = co_await pace::read_exact(stream, size);
                    ++queries;
                    const auto reply = encrypted_reply(pace::as_string_view(query), true).value();
                    std::string frame;
                    put16(frame, static_cast<unsigned>(reply.size()));
                    frame += reply;
                    co_await stream.write_all(pace::as_bytes(frame));
                    stream.finish_write();
                }
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(8s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            for (;;)
                            {
                                auto connection = std::make_shared<pace::quic::connection>(co_await listener.accept());
                                (void)group.spawn(
                                    [connection, &serve]() -> pace::task<void>
                                    {
                                        try
                                        {
                                            co_await serve(*connection);
                                        }
                                        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): client left
                                        {
                                        }
                                    }
                                );
                            }
                        }
                    );
                    co_await check_address(resolver, "address.pace.test.");
                    co_await check_exchange(resolver);
                    require(count.datagrams == 1 && count.streams == 0 && queries == 2, "DoQ bypassed open_datagram");
                    // After the idle timeout the connection and its path are closed; the next query opens new ones.
                    co_await pace::sleep_for(300ms);
                    co_await check_address(resolver, "address.pace.test.");
                    require(count.datagrams == 2 && queries == 3, "DoQ did not renew its custom path");
                    group.cancel();
                }
            );
        }
    );
}

namespace
{
// A datagram path whose operations never complete and ignore cancellation; only close() ends them.
class stuck_path
{
public:
    stuck_path(pace::io_context& io, std::shared_ptr<bool> closed)
        : io_(&io)
        , sending_(std::make_shared<pace::channel<bool>>(io, 1))
        , receiving_(std::make_shared<pace::channel<bool>>(io, 1))
        , closed_(std::move(closed))
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte>, pace::udp::endpoint)
    {
        (void)co_await pace::shield(wait(sending_));
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }

    pace::task<pace::received_datagram<pace::udp::endpoint>> receive_from(std::span<std::byte>)
    {
        (void)co_await pace::shield(wait(receiving_));
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }

    void close() noexcept
    {
        *closed_ = true;
        sending_->close();
        receiving_->close();
    }

    [[nodiscard]] pace::io_context& context() const noexcept
    {
        return *io_;
    }

private:
    static pace::task<std::optional<bool>> wait(std::shared_ptr<pace::channel<bool>> gate)
    {
        co_return co_await gate->receive();
    }

    pace::io_context* io_;
    std::shared_ptr<pace::channel<bool>> sending_, receiving_;
    std::shared_ptr<bool> closed_;
};
} // namespace

TEST_CASE("A DNS over QUIC path whose send never completes is closed after the connection fails")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto closed = std::make_shared<bool>(false);
            pace::dns::doq_options doq;
            doq.via.open_datagram =
                [closed](const pace::udp::endpoint&) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
            { co_return stuck_path(pace::this_context(), closed); };
            pace::dns::resolver_options settings;
            settings.servers = {"127.0.0.1:8853"};
            settings.upstream = pace::dns::dns_over_quic("localhost", client_trust(), std::move(doq));
            settings.timeout = 300ms;
            settings.tries = 1;
            pace::dns::resolver resolver(io, settings);
            const auto error = co_await failure_of(
                [&]() -> pace::task<void>
                { (void)co_await resolver.query("address.pace.test.", pace::dns::record_type::a); }
            );
            require(error == std::errc::timed_out, "a stuck DoQ path did not time out");
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (!*closed && std::chrono::steady_clock::now() < deadline)
            {
                co_await pace::sleep_for(10ms);
            }
            require(*closed, "the stuck DoQ path was never closed");
        }
    );
}
#endif
#endif
