#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <thread>

#ifndef _WIN32
#include <sys/socket.h>
#endif

#ifdef PACE_HAS_SOCKS5_GSSAPI
#include "proxy/stream_access.hpp"
#ifndef _WIN32
#include "proxy/gss_context.hpp"
#endif
#endif

namespace
{
#ifdef PACE_HAS_WEBSOCKET
// The payload of a WebSocket message as text, whether it arrived as text or binary.
[[maybe_unused]] std::string ws_text(const pace::websocket::message& value)
{
    if (const auto* text = std::get_if<std::string>(&value.payload))
    {
        return *text;
    }
    return std::string(pace::as_string_view(std::get<std::vector<std::byte>>(value.payload)));
}
#endif

using namespace pace;
using namespace pace::proxy;
using namespace pace::proxy::socks5::wire;
using namespace std::chrono_literals;
using pace::proxy::detail::dial;
using pace::proxy::detail::request_command;

// BIND and UDP ASSOCIATE are served only when enabled.
server_options all_commands(server_options options = {})
{
    options.allowed_commands = {command::connect, command::bind, command::udp_associate};
    return options;
}

std::vector<std::byte> bytes_of(std::string_view text)
{
    const auto bytes = pace::as_bytes(text);
    return {bytes.begin(), bytes.end()};
}

std::string text_of(std::span<const std::byte> bytes)
{
    return std::string(pace::as_string_view(bytes));
}

address proxy_address(const tcp::endpoint& ep)
{
    return {ep.address, ep.port};
}

std::string proxy_url(const tcp::endpoint& ep)
{
    return "socks5h://" + ep.address + ":" + std::to_string(ep.port);
}

TEST_CASE("all SOCKS5 replies survive wire and error-category conversion")
{
    CHECK(to_reply({1, dns::error_category()}) == reply::host_unreachable);
    constexpr std::array errors{
        std::errc{},
        std::errc::io_error,
        std::errc::permission_denied,
        std::errc::network_unreachable,
        std::errc::host_unreachable,
        std::errc::connection_refused,
        std::errc::timed_out,
        std::errc::operation_not_supported,
        std::errc::address_family_not_supported
    };
    for (std::size_t i = 0; i < errors.size(); ++i)
    {
        auto value = static_cast<reply>(i);
        CHECK(make_error_code(value) == errors[i]);
        CHECK(to_reply(std::make_error_code(errors[i])) == value);
        auto frame = encode_reply(value, {"2001:db8::1", 443});
        auto decoded = decode_reply(frame);
        CHECK(decoded.status == value);
        CHECK(decoded.bound.host == "2001:db8::1");
        CHECK(decoded.bound.port == 443);
    }
    CHECK(to_reply(std::make_error_code(std::errc::broken_pipe)) == reply::failure);
}

TEST_CASE("SOCKS5 framing rejects truncated and malformed fields")
{
    CHECK(select_method(greeting(bytes_of(std::string{0, 2})), bytes_of(std::string{2, 0})) == 2);
    CHECK(select_method(greeting(bytes_of(std::string{0})), bytes_of(std::string{2})) == 255);
    CHECK_THROWS_AS((void)decode_credentials(bytes_of(std::string{1, 1, 'u', 0})), std::system_error);
    CHECK_THROWS_AS((void)decode_request(bytes_of(std::string{5, 1, 0, 3, 1, 0, 0, 0})), std::system_error);
    CHECK_THROWS_AS((void)decode_request(bytes_of(std::string{5, 4, 0, 1})), std::system_error);
    for (auto host : {"192.0.2.1", "2001:db8::2", "proxy.example"})
    {
        auto encoded = encode_request(command::bind, {host, 8080});
        for (std::size_t i = 0; i < encoded.size(); ++i)
        {
            auto prefix = std::span<const std::byte>(encoded).first(i);
            CHECK(frame_size(phase::request, prefix) > i);
            CHECK_THROWS_AS((void)decode_request(prefix), std::system_error);
        }
        auto result = decode_request(encoded);
        CHECK(result.target.host == host);
        CHECK(result.target.port == 8080);
        CHECK(result.cmd == command::bind);
    }
}

TEST_CASE("UDP fragment queues enforce the five second deadline, sequence, destination and limit")
{
    address peer{"127.0.0.1", 53};
    auto now = reassembler::clock::now();
    auto frames = encode_udp(peer, pace::as_bytes("abcdef"), 12);
    REQUIRE(frames.size() == 3);
    reassembler queue(6);
    auto push = [&](std::size_t i, auto time) { return queue.push(decode_udp(frames[i]), time); };
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(1, now + 1s));
    CHECK_FALSE(push(2, now + 5s));
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(2, now));
    CHECK_FALSE(push(1, now));
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(1, now));
    auto complete = push(2, now + 4999ms);
    REQUIRE(complete);
    CHECK(text_of(complete->data) == "abcdef");
    CHECK_FALSE(queue.push({peer, 1, pace::as_bytes("12345")}, now));
    CHECK_FALSE(queue.push({peer, 130, pace::as_bytes("67")}, now));
    CHECK_FALSE(queue.push({peer, 1, pace::as_bytes("1")}, now));
    CHECK_FALSE(queue.push({{"::1", 53}, 130, pace::as_bytes("2")}, now));
    CHECK_THROWS_AS(
        (void)decode_udp(bytes_of(std::string{0, 0, static_cast<char>(128), 1, 0, 0, 0, 0, 0, 0})),
        std::system_error
    );
}

TEST_CASE("two SOCKS hops forward CONNECT and BIND checks the incoming peer")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands()));
                    chain path({proxy_url(listener.local_endpoint()), proxy_url(listener.local_endpoint())});
                    auto client = co_await path.connect(proxy_address(origin.local_endpoint()));
                    auto server = co_await origin.accept();
                    co_await pace::write(client, "request");
                    CHECK(text_of(co_await server.read_exact(7)) == "request");
                    co_await server.shutdown_write();
                    std::array<std::byte, 1> eof{};
                    CHECK(co_await client.read_some(eof) == 0);
                    auto bound = co_await open(proxy, command::bind, {"127.0.0.1", 0});
                    auto peer = co_await dial(bound.bound);
                    auto accepted = co_await receive_reply(bound.transport);
                    CHECK(accepted.port == peer.local_endpoint().port);
                    co_await pace::write(peer, "bind");
                    CHECK(text_of(co_await pace::read_exact(bound.transport, 4)) == "bind");
                    // A connection from an address the client did not name is closed, and the listening port stays
                    // open for the expected peer until bind_timeout.
                    auto reject = co_await open(proxy, command::bind, {"127.0.0.2", 0});
                    for (int attempt = 0; attempt < 2; ++attempt)
                    {
                        auto unexpected = co_await dial(reject.bound);
                        CHECK(co_await unexpected.read_some(eof) == 0);
                    }
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("BIND closes a stray connection and accepts the expected peer after it")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            server_options options;
            // The policy turns the first peer away, as a port scanner reaching the BIND port first would be.
            unsigned peers = 0;
            options.authorize_endpoint = [&](const access_request& req)
            { return req.cmd != command::bind || ++peers > 1; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto bound = co_await open(proxy, command::bind, {"127.0.0.1", 0});
                    auto stray = co_await dial(bound.bound);
                    std::array<std::byte, 1> eof{};
                    CHECK(co_await stray.read_some(eof) == 0);
                    auto peer = co_await dial(bound.bound);
                    const auto accepted = co_await receive_reply(bound.transport);
                    CHECK(accepted.port == peer.local_endpoint().port);
                    CHECK(peers == 2);
                    co_await pace::write(peer, "bind");
                    CHECK(text_of(co_await pace::read_exact(bound.transport, 4)) == "bind");
                    group.cancel();
                }
            );
        }
    );
}

#ifndef _WIN32
TEST_CASE("BIND survives peers that connect and reset at once")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            server_options options;
            bool expected = false;
            options.authorize_endpoint = [&](const access_request& req)
            { return req.cmd != command::bind || expected; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto bound = co_await open(proxy, command::bind, {"127.0.0.1", 0});
                    // The accepted socket of such a peer may have no peer address left to report.
                    for (int i = 0; i < 8; ++i)
                    {
                        auto stray = co_await tcp::connect(tcp::endpoint{bound.bound.host, bound.bound.port});
                        const linger abort{.l_onoff = 1, .l_linger = 0};
                        CHECK(::setsockopt(stray.native_handle(), SOL_SOCKET, SO_LINGER, &abort, sizeof(abort)) == 0);
                        stray.close();
                    }
                    // The server takes peers in order: once this one is closed, the resets are behind it.
                    auto marker = co_await dial(bound.bound);
                    std::array<std::byte, 1> eof{};
                    CHECK(co_await marker.read_some(eof) == 0);
                    expected = true;
                    auto peer = co_await dial(bound.bound);
                    const auto accepted = co_await receive_reply(bound.transport);
                    CHECK(accepted.port == peer.local_endpoint().port);
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("a UDP ASSOCIATE policy tells the association from its datagrams")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket allowed(io, {"127.0.0.1", 0}), denied(io, {"127.0.0.1", 0});
            const address permitted{"127.0.0.1", allowed.local_endpoint().port};
            const address refused{"127.0.0.1", denied.local_endpoint().port};
            unsigned setups = 0;
            unsigned refusals = 0;
            server_options options;
            // A destination allow-list. During setup the target is the client's declared source, not a destination.
            options.authorize = [&](const access_request& req)
            {
                if (req.cmd != command::udp_associate || req.phase == access_phase::request)
                {
                    CHECK(req.phase == access_phase::request);
                    CHECK(req.target == address{"0.0.0.0", 0});
                    ++setups;
                    return access_decision{.allow = true};
                }
                refusals += req.target != permitted;
                return access_decision{.allow = req.target == permitted};
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto association = co_await udp_association::attach(
                        co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {})
                    );
                    CHECK(setups == 1);
                    (void)co_await association.send_to(as_bytes(std::string_view("refused")), refused);
                    (void)co_await association.send_to(as_bytes(std::string_view("permitted")), permitted);
                    CHECK(text_of((co_await allowed.receive()).data) == "permitted");
                    CHECK(refusals == 1);
                    CHECK(setups == 1);
                    // The refused datagram was dropped before the permitted one was relayed.
                    co_await allowed.send(as_bytes(std::string_view("probe")), denied.local_endpoint());
                    CHECK(text_of((co_await denied.receive()).data) == "probe");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("UDP associations relay fragments and release their port on control EOF")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket peer(io, {"127.0.0.1", 0});
            bool released = false;
            server_options opts;
            opts.report = [&](const access_request& req, relay_result, std::error_code)
            {
                if (req.cmd == command::udp_associate)
                {
                    released = true;
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(opts)));
                    auto binding = co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {});
                    auto endpoint = binding.bound;
                    auto association = co_await udp_association::attach(std::move(binding));
                    const std::string payload = "fragmented datagram";
                    CHECK(
                        co_await association
                            .send_to(as_bytes(payload), {peer.local_endpoint().address, peer.local_endpoint().port}, 13)
                        == payload.size()
                    );
                    auto incoming = co_await peer.receive();
                    CHECK(text_of(incoming.data) == payload);
                    co_await peer.send(pace::as_bytes("response"), incoming.sender);
                    auto response = co_await association.receive_from();
                    CHECK(text_of(response.data) == "response");
                    CHECK(response.target.port == peer.local_endpoint().port);
                    association.close();
                    while (!released)
                    {
                        co_await io.yield();
                    }
                    udp::socket again(io, {endpoint.host, endpoint.port});
                    CHECK(again.local_endpoint().port == endpoint.port);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("CIDR access rules match complete and partial bytes in both families")
{
    CHECK(in_subnet("127.0.0.1", "127.0.0.0/8"));
    CHECK_FALSE(in_subnet("192.0.2.128", "192.0.2.0/25"));
    CHECK(in_subnet("2001:db8::f", "2001:db8::/124"));
    CHECK_FALSE(in_subnet("2001:db8::10", "2001:db8::/124"));
    CHECK_FALSE(in_subnet("127.0.0.1", "::/0"));
    CHECK_THROWS_AS((void)in_subnet("::1", "::/129"), std::invalid_argument);
}

struct private_method
{
    static constexpr std::uint8_t id = 128;

    task<std::string> authenticate(stream&, role, std::size_t) const
    {
        co_return "private";
    }
};

TEST_CASE("authenticated access can deny or rewrite a destination and charge the authenticated user")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            password_method password{
                {},
                [&](const password_request& request) -> task<bool>
                {
                    co_await io.yield();
                    CHECK(in_subnet(request.source.address, "127.0.0.0/8"));
                    co_return request.login.username == "member" && request.login.password == "secret";
                }
            };
            server_options options;
            options.bytes_per_second = 1000;
            options.authorize = [&](const access_request& req)
            {
                CHECK(in_subnet(req.source.address, "127.0.0.0/8"));
                return access_decision{.allow = req.user == "member", .target = proxy_address(origin.local_endpoint())};
            };
            std::size_t bytes = 0;
            options.before_write = [&](const access_request& req, relay_direction dir, std::size_t count) -> task<void>
            {
                CHECK(req.user == "member");
                CHECK(dir == relay_direction::a_to_b);
                bytes += count;
                co_return;
            };
            auto peer = proxy_address(listener.local_endpoint());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, options, authentication{private_method{}, password}));
                    auto control = co_await dial(peer);
                    authentication methods{password_method{{"member", "secret"}, {}}, private_method{}};
                    CHECK(co_await methods.negotiate(control, role::client) == "private");
                    auto denied = co_await as_result(request_command(control, command::connect, {"denied.invalid", 1}));
                    CHECK(denied.error() == std::errc::permission_denied);
                    auto bad = co_await as_result(open(
                        peer,
                        command::connect,
                        {"ignored.invalid", 1},
                        authentication{password_method{{"member", "wrong"}, {}}}
                    ));
                    CHECK(bad.error() == std::errc::permission_denied);
                    chain route({"socks5h://member:s%65cret@127.0.0.1:" + std::to_string(peer.port)});
                    auto tunnel = co_await route.connect({"rewrite.invalid", 1});
                    auto dest = co_await origin.accept();
                    auto start = std::chrono::steady_clock::now();
                    co_await pace::write(tunnel, std::string(50, 'a'));
                    CHECK((co_await dest.read_exact(50)).size() == 50);
                    CHECK(bytes == 50);
                    CHECK(std::chrono::steady_clock::now() - start >= 45ms);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("BIND and handshake deadlines release a limited listener slot")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto peer = proxy_address(listener.local_endpoint());
            server_options options;
            options.max_connections = 1;
            options.handshake_timeout = 80ms;
            options.bind_timeout = 30ms;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto waiting = co_await dial(peer);
                    auto extra = co_await dial(peer);
                    std::array<std::byte, 1> byte{};
                    CHECK(co_await extra.read_some(byte) == 0);
                    CHECK(co_await waiting.read_some(byte) == 0);
                    auto bound = co_await open(peer, command::bind, {});
                    auto expired = co_await as_result(receive_reply(bound.transport));
                    CHECK(expired.error() == std::errc::timed_out);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("UDP source filtering and idle expiry isolate simultaneous associations")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket legitimate(io, {"127.0.0.1", 0}), other(io, {"127.0.0.1", 0}), echo(io, {"127.0.0.1", 0});
            server_options opts;
            opts.udp_idle_timeout = 120ms;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(opts)));
                    auto a = co_await open(
                        proxy_address(listener.local_endpoint()),
                        command::udp_associate,
                        {"127.0.0.1", legitimate.local_endpoint().port}
                    );
                    auto b = co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {});
                    CHECK(a.bound.port != b.bound.port);
                    auto target = address{"127.0.0.1", echo.local_endpoint().port};
                    co_await other.send(
                        encode_udp(target, pace::as_bytes("bad")).front(),
                        {a.bound.host, a.bound.port}
                    );
                    co_await legitimate.send(
                        encode_udp(target, pace::as_bytes("allowed")).front(),
                        {a.bound.host, a.bound.port}
                    );
                    auto data = co_await echo.receive();
                    CHECK(text_of(data.data) == "allowed");
                    auto association = co_await udp_association::attach(std::move(b));
                    auto finished = co_await as_result(association.receive_from());
                    CHECK_FALSE(finished);
                    group.cancel();
                }
            );
        }
    );
}

task<tcp::stream> raw_socks(const tcp::endpoint& peer)
{
    auto client = co_await tcp::connect(peer);
    co_await pace::write(client, std::string{5, 1, 0});
    CHECK(text_of(co_await client.read_exact(2)) == std::string{5, 0});
    co_return client;
}

#if defined(__linux__)
TEST_CASE("SOCKS relay unwraps TCP after replaying buffered input")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto socket = co_await listener.accept();
            const auto fd = socket.native_handle();
            stream wrapped(std::move(socket), bytes_of("replayed"));
            CHECK(relay_access::splice_socket(wrapped, true) == nullptr);
            CHECK(relay_access::splice_socket(wrapped, false) == nullptr);
            CHECK(text_of(co_await pace::read_exact(wrapped, 8)) == "replayed");
            auto* raw = relay_access::splice_socket(wrapped, true);
            REQUIRE(raw);
            CHECK(raw->native_handle() == fd);
            CHECK(relay_access::splice_socket(wrapped, false) == raw);
            wrapped.close();
            CHECK(relay_access::splice_socket(wrapped, true) == nullptr);
        }
    );
}
#endif

TEST_CASE("non-loopback SOCKS listeners require authentication, authorization or explicit opt-in")
{
    CHECK_THROWS_AS(
        pace::run(
            [](io_context& io) -> task<void>
            {
                auto listener = tcp::listen(io, {"0.0.0.0", 0});
                co_await with_deadline(deadline::after(50ms), serve(listener, all_commands()));
            }
        ),
        std::invalid_argument
    );
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"0.0.0.0", 0});
            const tcp::endpoint peer{"127.0.0.1", listener.local_endpoint().port};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, {.allow_open_relay = true}));
                    auto control = co_await raw_socks(peer);
                    CHECK(control.is_open());
                    group.cancel();
                }
            );
        }
    );
}

static_assert(authentication_policy<authentication<no_auth>>);
static_assert(authentication_policy<authentication<password_method, no_auth>>);
static_assert(!authentication_policy<no_auth>);
static_assert(authentication<password_method>::requires_authentication);
static_assert(!authentication<password_method, no_auth>::requires_authentication);
static_assert(std::is_error_code_enum_v<reply>);

TEST_CASE("SOCKS servers serve CONNECT only by default and decisions deny by default")
{
    const std::error_code denied = reply::denied;
    CHECK(denied == std::errc::permission_denied);
    CHECK_FALSE(access_decision{}.allow);
    CHECK_FALSE(in_subnet("localhost", "127.0.0.0/8"));
    CHECK(server_options{}.relay.idle_timeout == std::chrono::minutes(5));
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            const address target{"127.0.0.1", origin.local_endpoint().port};
            server_options options;
            unsigned decisions = 0;
            options.authorize = [&](const access_request& req) -> task<access_decision>
            {
                co_await io.yield();
                ++decisions;
                if (req.target.port == 1)
                {
                    co_return access_decision{};
                }
                co_return access_decision{.allow = true};
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, options));
                    for (auto cmd : {command::bind, command::udp_associate})
                    {
                        auto client = co_await raw_socks(listener.local_endpoint());
                        co_await pace::write(client, encode_request(cmd, {}));
                        CHECK(decode_reply(co_await client.read_exact(10)).status == reply::command_unsupported);
                    }
                    CHECK(decisions == 0);
                    auto refused = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(refused, encode_request(command::connect, {"127.0.0.1", 1}));
                    CHECK(decode_reply(co_await refused.read_exact(10)).status == reply::denied);
                    auto client = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(client, encode_request(command::connect, target));
                    CHECK(decode_reply(co_await client.read_exact(10)).status == reply::success);
                    auto accepted = co_await origin.accept();
                    CHECK(accepted.is_open());
                    // Without authorize_endpoint, the resolved endpoint is checked with authorize as well.
                    CHECK(decisions == 3);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("server policy sees normalized endpoints after rewriting and resolution")
{
    CHECK(in_subnet("::ffff:127.0.0.1", "127.0.0.0/8"));
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            auto legacy = tcp::listen(io, {"127.0.0.1", 0});
            auto target = proxy_address(origin.local_endpoint());
            server_options options;
            server_options fallback;
            fallback.authorize = [](const access_request& req)
            { return access_decision{.allow = req.target.host == "localhost"}; };
            std::vector<std::string> inspected;
            bool allow_v4 = false;
            options.authorize = [&](const access_request& req)
            {
                CHECK((req.target.host == "127.0.0.1" || req.target.host == "rewrite.invalid"));
                return access_decision{.allow = true, .target = address{"localhost", target.port}};
            };
            options.authorize_endpoint = [&](const access_request& req)
            {
                inspected.push_back(req.target.host);
                CHECK(req.target.port == target.port);
                CHECK((req.target.host == "127.0.0.1" || req.target.host == "::1"));
                return allow_v4 && req.target.host == target.host;
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    (void)group.spawn(serve(legacy, all_commands(fallback)));
                    auto legacy_client = co_await raw_socks(legacy.local_endpoint());
                    co_await pace::write(legacy_client, encode_request(command::connect, {"localhost", target.port}));
                    CHECK(decode_reply(co_await legacy_client.read_exact(10)).status == reply::denied);
                    auto client = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(client, encode_request(command::connect, {"::ffff:127.0.0.1", 1}));
                    CHECK(decode_reply(co_await client.read_exact(10)).status == reply::denied);
                    CHECK(std::find(inspected.begin(), inspected.end(), "127.0.0.1") != inspected.end());

                    allow_v4 = true;
                    auto allowed = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(allowed, encode_request(command::connect, {"rewrite.invalid", 1}));
                    CHECK(decode_reply(co_await allowed.read_exact(10)).status == reply::success);
                    auto connected = co_await origin.accept();
                    CHECK(connected.is_open());
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("orphan and denied datagrams cannot pin a provisional UDP source")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket legitimate(io, {"127.0.0.1", 0}), other(io, {"127.0.0.1", 0}), echo(io, {"127.0.0.1", 0});
            const address allowed{"127.0.0.1", echo.local_endpoint().port};
            bool denied = false;
            server_options options;
            options.authorize_endpoint = [&](const access_request& req)
            {
                if (req.target.port != allowed.port)
                {
                    denied = true;
                    return false;
                }
                return true;
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto client = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(client, encode_request(command::udp_associate, {}));
                    const auto bound = decode_reply(co_await client.read_exact(10)).bound;
                    const udp::endpoint relay{bound.host, bound.port};

                    auto parts = encode_udp(allowed, pace::as_bytes("fragmented"), 14);
                    co_await other.send(parts.back(), relay);
                    co_await other.send(encode_udp({"127.0.0.1", 0}, pace::as_bytes("denied")).front(), relay);
                    for (unsigned i = 0; i < 100 && !denied; ++i)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    test::require(denied, "numeric UDP policy must deny the first complete datagram");
                    for (const auto& part : parts)
                    {
                        co_await legitimate.send(part, relay);
                    }
                    auto forwarded = co_await with_deadline(deadline::after(500ms), echo.receive());
                    CHECK(text_of(forwarded.data) == "fragmented");
                    co_await echo.send(pace::as_bytes("reply"), forwarded.sender);
                    auto answer = co_await with_deadline(deadline::after(500ms), legitimate.receive());
                    CHECK(text_of(decode_udp(answer.data).data) == "reply");
                    co_await other.send(encode_udp(allowed, pace::as_bytes("wrong source")).front(), relay);
                    co_await legitimate.send(encode_udp(allowed, pace::as_bytes("pinned source")).front(), relay);
                    CHECK(
                        text_of((co_await with_deadline(deadline::after(500ms), echo.receive())).data)
                        == "pinned source"
                    );
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("an already bound UDP socket can use its declared endpoint")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket client(io, {"127.0.0.1", 0}), other(io, {"127.0.0.1", 0}), echo(io, {"127.0.0.1", 0});
            const auto local = client.local_endpoint();
            server_options options;
            options.authorize = [&](const access_request&)
            { return access_decision{.allow = true, .target = address{"127.0.0.1", other.local_endpoint().port}}; };
            const address target{"127.0.0.1", echo.local_endpoint().port};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto ctl = co_await open(
                        proxy_address(listener.local_endpoint()),
                        command::udp_associate,
                        {local.address, local.port}
                    );
                    auto relay = udp::endpoint{ctl.bound.host, ctl.bound.port};
                    auto association = co_await udp_association::attach(std::move(ctl), std::move(client));
                    CHECK(association.local_endpoint().port == local.port);
                    co_await other.send(encode_udp(target, pace::as_bytes("wrong port")).front(), relay);
                    // The policy rewrite must apply to UDP destinations but not source admission.
                    // Use an echo socket on the rewritten port to observe which source was admitted.
                    co_await association.send_to(as_bytes("declared port"), target);
                    auto packet = co_await with_deadline(deadline::after(500ms), other.receive());
                    CHECK(text_of(packet.data) == "declared port");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("BIND control EOF releases the accept socket and connection slot")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            server_options options;
            options.max_connections = 1;
            options.bind_timeout = 10s;
            channel<int> released(io, 1);
            options.report = [&](const access_request& req, relay_result, std::error_code)
            {
                if (req.cmd == command::bind)
                {
                    (void)released.try_send(1);
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto client = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(client, encode_request(command::bind, {}));
                    const auto bound = decode_reply(co_await client.read_exact(10)).bound;
                    client.close();
                    co_await with_deadline(
                        deadline::after(500ms),
                        [&]() -> task<void> { (void)co_await released.receive(); }
                    );
                    auto closed = co_await as_result(tcp::connect(tcp::endpoint{bound.host, bound.port}));
                    CHECK(closed.error() == std::errc::connection_refused);
                    auto next = co_await raw_socks(listener.local_endpoint());
                    CHECK(next.is_open());
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("cancelled UDP writes return their rate limit reservations")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket sender(io, {"127.0.0.1", 0}), echo(io, {"127.0.0.1", 0}), unused(io, {"127.0.0.1", 0});
            server_options options;
            options.bytes_per_second = 100;
            channel<int> started(io, 1), released(io, 1);
            options.authorize_endpoint = [&](const access_request& req)
            {
                if (req.target.port == unused.local_endpoint().port)
                {
                    (void)started.try_send(1);
                }
                return true;
            };
            options.report = [&](const access_request&, relay_result, std::error_code) { (void)released.try_send(1); };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto proxy = proxy_address(listener.local_endpoint());
                    auto pending = co_await open(proxy, command::udp_associate, {});
                    auto next = co_await open(proxy, command::udp_associate, {});
                    auto target = address{"127.0.0.1", echo.local_endpoint().port};
                    co_await sender.send(
                        encode_udp({"127.0.0.1", unused.local_endpoint().port}, pace::as_bytes(std::string(240, 'x')))
                            .front(),
                        {pending.bound.host, pending.bound.port}
                    );
                    co_await with_deadline(
                        deadline::after(500ms),
                        [&]() -> task<void> { (void)co_await started.receive(); }
                    );
                    co_await sender.send(
                        encode_udp(target, pace::as_bytes("y")).front(),
                        {next.bound.host, next.bound.port}
                    );
                    pending.transport.close();
                    co_await with_deadline(
                        deadline::after(500ms),
                        [&]() -> task<void> { (void)co_await released.receive(); }
                    );
                    const auto result = co_await with_deadline(deadline::after(500ms), echo.receive());
                    CHECK(text_of(result.data) == "y");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("the per-user rate limiter queues TCP writes while dropping excess UDP datagrams")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket sender(io, {"127.0.0.1", 0}), receiver(io, {"127.0.0.1", 0});
            server_options options;
            options.bytes_per_second = 4096;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    const auto proxy = proxy_address(listener.local_endpoint());
                    const auto target = proxy_address(origin.local_endpoint());
                    auto udp_control = co_await open(proxy, command::udp_associate, {});
                    const udp::endpoint udp_relay{udp_control.bound.host, udp_control.bound.port};
                    const address udp_target{"127.0.0.1", receiver.local_endpoint().port};
                    std::vector<stream> clients;
                    std::vector<tcp::stream> accepts;
                    for (unsigned i = 0; i < 66; ++i)
                    {
                        auto client = co_await open(proxy, command::connect, target);
                        clients.push_back(std::move(client.transport));
                        accepts.push_back(co_await origin.accept());
                    }

                    // Keep the head busy while all other relays queue their first write.
                    const std::string head(8192, 'x');
                    co_await pace::write(clients.front(), head);
                    co_await io.sleep_for(20ms);
                    for (std::size_t i = 1; i < clients.size(); ++i)
                    {
                        co_await pace::write(clients[i], "x");
                    }
                    co_await io.sleep_for(20ms);
                    co_await sender.send(encode_udp(udp_target, pace::as_bytes("excess")).front(), udp_relay);

                    const auto expires = deadline::after(10s);
                    CHECK(text_of(co_await with_deadline(expires, accepts.front().read_exact(head.size()))) == head);
                    for (std::size_t i = 1; i < accepts.size(); ++i)
                    {
                        INFO(i);
                        CHECK(text_of(co_await with_deadline(expires, accepts[i].read_exact(1))) == "x");
                    }
                    co_await sender.send(encode_udp(udp_target, pace::as_bytes("after backlog")).front(), udp_relay);
                    CHECK(text_of((co_await with_deadline(expires, receiver.receive())).data) == "after backlog");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("shared-port negotiation includes the first byte and its elapsed time")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            server_options options;
            options.handshake.negotiation_timeout = 240ms;
            options.handshake_timeout = 2s;
            options.handoff = [](tcp::stream, std::vector<std::byte>) -> task<void> { co_return; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto idle = co_await tcp::connect(listener.local_endpoint());
                    auto partial = co_await tcp::connect(listener.local_endpoint());
                    co_await io.sleep_for(160ms);
                    co_await pace::write(partial, std::string(1, 5));
                    std::array<std::byte, 1> byte{};
                    CHECK(co_await with_deadline(deadline::after(150ms), idle.read_some(byte)) == 0);
                    CHECK(co_await with_deadline(deadline::after(100ms), partial.read_some(byte)) == 0);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("UDP setup and replies stay within the request budget")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            server_options options;
            options.handshake.request_timeout = 40ms;
            options.authorize = [](const access_request&)
            {
                std::this_thread::sleep_for(65ms);
                return access_decision{.allow = true};
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto client = co_await raw_socks(listener.local_endpoint());
                    co_await pace::write(client, encode_request(command::udp_associate, {}));
                    CHECK(decode_reply(co_await client.read_exact(10)).status == reply::ttl_expired);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("nested UDP uses one fragmentation layer and rejects impossible sends")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket echo(io, {"127.0.0.1", 0});
            const address target{"127.0.0.1", echo.local_endpoint().port};
            unsigned outbound = 0;
            server_options options;
            options.authorize_endpoint = [&](const access_request& req)
            {
                if (req.cmd == command::udp_associate && req.target.port != target.port)
                {
                    ++outbound;
                }
                return true;
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    auto url = proxy_url(listener.local_endpoint());
                    auto route = chain({url, url, url});
                    auto udp = co_await route.associate();
                    // Three IPv4 headers consume 30 bytes, leaving 10 bytes in each 40-byte packet.
                    const std::string payload(29, 'x');
                    CHECK(co_await udp.send_to(as_bytes(payload), target, 40) == payload.size());
                    CHECK(text_of((co_await with_deadline(deadline::after(500ms), echo.receive())).data) == payload);
                    CHECK(outbound == 6);
                    for (auto [bytes, mtu] : {std::pair{1U, 30U}, {128U, 31U}})
                    {
                        bool rejected = false;
                        try
                        {
                            auto data = std::string(bytes, 'x');
                            (void)co_await udp.send_to(as_bytes(data), target, mtu);
                        }
                        catch (const std::invalid_argument&)
                        {
                            rejected = bytes == 1;
                        }
                        catch (const std::system_error& error)
                        {
                            rejected = bytes == 128 && error.code() == std::errc::message_size;
                        }
                        CHECK(rejected);
                    }
                    group.cancel();
                }
            );
        }
    );
}

struct scoped_env
{
    const char* name;
    std::optional<std::string> previous;

    scoped_env(const char* variable, const char* value)
        : name(variable)
    {
        if (const char* old = std::getenv(name))
        {
            previous.emplace(old);
        }
        update(value);
    }

    scoped_env(const scoped_env&) = delete;
    scoped_env& operator=(const scoped_env&) = delete;

    ~scoped_env()
    {
        update(previous ? previous->c_str() : nullptr);
    }

    void update(const char* value) const
    {
#ifdef _WIN32
        _putenv_s(name, value ? value : "");
#else
        if (value)
        {
            setenv(name, value, 1);
        }
        else
        {
            unsetenv(name);
        }
#endif
    }
};

TEST_CASE("NO_PROXY matches numeric addresses by value and DNS suffixes by label")
{
    const scoped_env all("all_proxy", "http://127.0.0.1:1");
    const scoped_env no("no_proxy", "127.0.0.1,[2001:db8::1]:443,192.0.2.0/24,.ExAmPlE.");
    CHECK(chain::from_environment({"127.0.0.1", 80}).empty());
    CHECK_FALSE(chain::from_environment({"www.127.0.0.1", 80}).empty());
    CHECK(chain::from_environment({"::ffff:127.0.0.1", 80}).empty());
    CHECK(chain::from_environment({"2001:0DB8:0:0::1", 443}).empty());
    CHECK_FALSE(chain::from_environment({"2001:0DB8:0:0::1", 80}).empty());
    CHECK(chain::from_environment({"::ffff:192.0.2.200", 80}).empty());
    CHECK(chain::from_environment({"svc.EXAMPLE.", 80}).empty());
    CHECK_FALSE(chain::from_environment({"svc.notexample", 80}).empty());
    CHECK_FALSE(chain::from_environment({"bad@.example", 80}).empty());
}

TEST_CASE("environment proxies ignore uppercase HTTP_PROXY inside a CGI request")
{
    const scoped_env lower("http_proxy", nullptr), all("all_proxy", nullptr), lower_all("ALL_PROXY", nullptr);
    const scoped_env none("no_proxy", nullptr), upper_none("NO_PROXY", nullptr), cgi("REQUEST_METHOD", nullptr);
    const scoped_env upper("HTTP_PROXY", "http://127.0.0.1:1"), secure("HTTPS_PROXY", "http://127.0.0.1:2");
    CHECK_FALSE(chain::from_environment({"origin.example", 80}).empty());
    CHECK_FALSE(chain::from_environment({"origin.example", 443}, "https").empty());
    {
        const scoped_env request("REQUEST_METHOD", "GET");
        CHECK(chain::from_environment({"origin.example", 80}).empty());
        CHECK_FALSE(chain::from_environment({"origin.example", 443}, "https").empty());
        const scoped_env chosen("http_proxy", "http://127.0.0.1:3");
#if defined(_WIN32)
        // Windows environment names ignore case: this is HTTP_PROXY again, so CGI ignores it too.
        CHECK(chain::from_environment({"origin.example", 80}).empty());
#else
        CHECK_FALSE(chain::from_environment({"origin.example", 80}).empty());
#endif
    }
    CHECK_THROWS_AS((void)chain::from_environment({"origin.example", 80}, "HTTP"), std::invalid_argument);
    CHECK_THROWS_AS((void)chain::from_environment({"origin.example", 80}, ""), std::invalid_argument);
}

task<void> read_http_head(tcp::stream& peer)
{
    auto head = text_of(co_await peer.read_exact(4));
    while (head != "\r\n\r\n")
    {
        head = head.substr(1) + text_of(co_await peer.read_exact(1));
    }
}

TEST_CASE("HTTP CONNECT validates each complete response head and preserves tunnel bytes")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto route = chain({"http://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            const std::string status = "HTTP/1.1 200 OK\r\n";
            const std::string prefix = status + "X: ";
            const auto exact = prefix + std::string(16384 - prefix.size() - 4, 'a') + "\r\n\r\n";
            const std::array bad{
                std::string("HTTP/1.1 200OK\r\n\r\n"),
                std::string("HTTP/1.1 200 \x01\r\n\r\n"),
                status + "missing colon\r\n\r\n",
                status + "X : forbidden whitespace\r\n\r\n",
                status + "X: valid\r\n folded\r\n\r\n",
                status + "X: control" + char(1) + "\r\n\r\n",
                std::string("HTTP/1.1 103 Early Hints\r\nbroken\r\n\r\n") + status + "\r\n"
            };
            auto send_head = [&](std::string wire) -> task<void>
            {
                auto proxy = co_await listener.accept();
                co_await read_http_head(proxy);
                co_await pace::write(proxy, std::move(wire));
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    const address target{"example.com", 443};
                    for (std::string_view line : {"HTTP/1.1 200 OK", "HTTP/1.1 200", "HTTP/1.0 200", "HTTP/1.1 200 "})
                    {
                        INFO(line);
                        (void)group.spawn(send_head(std::string(line) + "\r\n\r\nz"));
                        auto tunnel = co_await route.connect(target);
                        CHECK(text_of(co_await pace::read_exact(tunnel, 1)) == "z");
                    }
                    for (const auto& malformed : bad)
                    {
                        (void)group.spawn(send_head(malformed));
                        const auto result = co_await as_result(route.connect(target));
                        CHECK(result.error() == std::errc::protocol_error);
                    }
                    (void)group.spawn(send_head(exact + "z"));
                    auto tunnel = co_await route.connect(target);
                    CHECK(text_of(co_await pace::read_exact(tunnel, 1)) == "z");
                    const auto payload = "tunnel data" + std::string(2048, '\0');
                    const auto interim_and_final = "HTTP/1.1 100 Continue\r\n\r\n" + prefix;
                    // Split the final head delimiter across two reads when the socket has the whole response ready.
                    const auto padded = interim_and_final + std::string(1022 - interim_and_final.size(), 'a');
                    (void)group.spawn(send_head(padded + "\r\n\r\n" + payload));
                    auto buffered = co_await route.connect(target);
                    CHECK(text_of(co_await pace::read_exact(buffered, payload.size())) == payload);
                    (void)group.spawn(send_head("HTTP/1.1 100 Continue\r\n\r\n" + exact));
                    const auto too_large = co_await as_result(route.connect(target));
                    CHECK(too_large.error() == std::errc::message_size);
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("proxied WebSocket Upgrade inherits the tunnel deadline and cancellation")
{
    for (const bool cancel : {false, true})
    {
        pace::run(
            [&](io_context& io) -> task<void>
            {
                auto listener = tcp::listen(io, {"127.0.0.1", 0});
                auto route = chain({"http://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
                cancellation_source source;
                auto respond = [&]() -> task<void>
                {
                    auto proxy = co_await listener.accept();
                    co_await read_http_head(proxy);
                    co_await io.sleep_for(80ms);
                    const auto peer_deadline = deadline::after(200ms);
                    co_await pace::write(proxy, "HTTP/1.1 200 Connection Established\r\n\r\n");
                    co_await read_http_head(proxy);
                    if (cancel)
                    {
                        source.request_cancellation();
                    }
                    // Observe the close before a fresh 240 ms Upgrade budget could expire.
                    // Sending a late response after the close can reset the peer socket on Windows.
                    std::array<std::byte, 1> byte{};
                    const auto closed =
                        co_await with_deadline(cancel ? deadline::after(1s) : peer_deadline, proxy.read_some(byte));
                    CHECK(closed == 0);
                };
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto peer = group.spawn(respond());
                        // The whole connect, through the proxy and the Upgrade, runs under one 240 ms budget.
                        auto result = co_await as_result(with_options(
                            {.cancellation = source.token(), .deadline = deadline::after(240ms)},
                            websocket::connect({"127.0.0.1", 80}, "example.com", {.proxy = route})
                        ));
                        CHECK(result.error() == (cancel ? std::errc::operation_canceled : std::errc::timed_out));
                        co_await std::move(peer);
                    }
                );
            }
        );
    }
}
#endif

#ifdef PACE_HAS_SOCKS5_GSSAPI
#ifndef _WIN32
TEST_CASE("Kerberos acceptor accepts an initiator without provider replay checks")
{
    if (!std::getenv("PACE_TEST_KERBEROS"))
    {
        return;
    }

    struct initiator_context
    {
        gss_name_t target = GSS_C_NO_NAME;
        gss_ctx_id_t context = GSS_C_NO_CONTEXT;
        gss_buffer_desc token = GSS_C_EMPTY_BUFFER;

        ~initiator_context()
        {
            OM_uint32 minor{};
            gss_release_buffer(&minor, &token);
            gss_delete_sec_context(&minor, &context, GSS_C_NO_BUFFER);
            gss_release_name(&minor, &target);
        }
    } initiator;

    std::string service = "socks@localhost";
    gss_buffer_desc target{service.size(), service.data()};
    OM_uint32 minor{};
    REQUIRE(gss_import_name(&minor, &target, GSS_C_NT_HOSTBASED_SERVICE, &initiator.target) == GSS_S_COMPLETE);
    const auto status = gss_init_sec_context(
        &minor,
        GSS_C_NO_CREDENTIAL,
        &initiator.context,
        initiator.target,
        GSS_C_NO_OID,
        GSS_C_MUTUAL_FLAG | GSS_C_INTEG_FLAG | GSS_C_CONF_FLAG,
        0,
        GSS_C_NO_CHANNEL_BINDINGS,
        GSS_C_NO_BUFFER,
        nullptr,
        &initiator.token,
        nullptr,
        nullptr
    );
    REQUIRE(status == GSS_S_CONTINUE_NEEDED);
    REQUIRE(initiator.token.length > 0);

    gss_context acceptor(role::server, service, false);
    auto [done, response] = acceptor.step({static_cast<const char*>(initiator.token.value), initiator.token.length});
    CHECK(done);
    CHECK_FALSE(response.empty());
}
#endif

TEST_CASE("Kerberos protected UDP tolerates gaps and reordering and rejects replays")
{
    if (!std::getenv("PACE_TEST_KERBEROS"))
    {
        return;
    }
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket client(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            authentication kerberos{gss_method{"socks@localhost", gss_protection::integrity}};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(), kerberos));
                    auto binding =
                        co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {}, kerberos);
                    const address target{"127.0.0.1", origin.local_endpoint().port};
                    const udp::endpoint relay{binding.bound.host, binding.bound.port};
                    auto record = [&](std::string_view payload)
                    {
                        return pace::proxy::detail::stream_access::protect_packet(
                            binding.transport,
                            encode_udp(target, pace::as_bytes(payload)).front()
                        );
                    };
                    (void)record("lost");
                    auto earlier = record("reordered");
                    auto later = record("ahead of gap");
                    co_await client.send(later, relay);
                    co_await client.send(earlier, relay);
                    co_await client.send(later, relay);
                    co_await client.send(record("fresh"), relay);

                    std::optional<udp::endpoint> proxy_source;
                    for (const auto* expected : {"ahead of gap", "reordered", "fresh"})
                    {
                        auto data = co_await with_deadline(deadline::after(900ms), origin.receive());
                        CHECK(text_of(data.data) == expected);
                        proxy_source = data.sender;
                    }

                    for (const auto* payload : {"discarded reply", "early reply", "late reply"})
                    {
                        co_await origin.send(pace::as_bytes(payload), *proxy_source);
                    }
                    (void)co_await with_deadline(deadline::after(900ms), client.receive());
                    auto early = co_await with_deadline(deadline::after(900ms), client.receive());
                    auto late = co_await with_deadline(deadline::after(900ms), client.receive());
                    CHECK(
                        text_of(decode_udp(
                                    pace::proxy::detail::stream_access::unprotect_packet(binding.transport, late.data)
                        )
                                    .data)
                        == "late reply"
                    );
                    CHECK(
                        text_of(decode_udp(
                                    pace::proxy::detail::stream_access::unprotect_packet(binding.transport, early.data)
                        )
                                    .data)
                        == "early reply"
                    );
                    CHECK_THROWS_AS(
                        pace::proxy::detail::stream_access::unprotect_packet(binding.transport, late.data),
                        std::system_error
                    );

                    auto tcp_origin = tcp::listen(io, {"127.0.0.1", 0});
                    auto connected = co_await open(
                        proxy_address(listener.local_endpoint()),
                        command::connect,
                        proxy_address(tcp_origin.local_endpoint()),
                        kerberos
                    );
                    auto accepted = co_await tcp_origin.accept();
                    (void)pace::proxy::detail::stream_access::protect_packet(
                        connected.transport,
                        pace::as_bytes("skip a protected sequence number")
                    );
                    co_await pace::write(connected.transport, "must be rejected on TCP");
                    std::array<std::byte, 32> bytes{};
                    CHECK(co_await with_deadline(deadline::after(900ms), accepted.read_some(bytes)) == 0);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Kerberos authentication sends no frame larger than max_auth_bytes")
{
    if (!std::getenv("PACE_TEST_KERBEROS"))
    {
        return;
    }
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto server = group.spawn(
                        [&]() -> task<void>
                        {
                            auto socket = co_await listener.accept();
                            CHECK(text_of(co_await socket.read_exact(3)) == std::string{5, 1, 1});
                            co_await pace::write(socket, std::string{5, 1});
                            std::array<std::byte, 4> bytes{};
                            CHECK(co_await with_deadline(deadline::after(900ms), socket.read_some(bytes)) == 0);
                        }
                    );
                    const auto result = co_await as_result(open(
                        proxy_address(listener.local_endpoint()),
                        command::connect,
                        {"127.0.0.1", 1},
                        authentication{gss_method{"socks@localhost"}},
                        {.max_auth_bytes = 4}
                    ));
                    CHECK(result.error() == std::errc::message_size);
                    co_await std::move(server);
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP1
TEST_CASE("HTTP and SOCKS5 share a listener and both hostname modes reach HTTP")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            std::string requested;
            server_options options;
            options.authorize = [&](const access_request& req)
            {
                requested = req.target.host;
                return access_decision{.allow = true, .target = address{"127.0.0.1", req.target.port}};
            };
            options.authorize_endpoint = [](const access_request&) { return true; };
            options.handoff = [](tcp::stream socket, std::vector<std::byte> prefix) -> task<void>
            {
                co_await http1::serve_connection(
                    std::move(socket),
                    [](http::request request) -> task<http::response> { co_return http::text(request.target); },
                    {},
                    prefix
                );
            };
            auto port = std::to_string(listener.local_endpoint().port);
            auto url = "http://localhost:" + port + "/shared";
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands(options)));
                    CHECK((co_await http1::async_get(io, url)).body == "/shared");
                    chain remote({"socks5h://127.0.0.1:" + port});
                    CHECK((co_await http1::async_get(io, url, {}, {.proxy = &remote})).body == "/shared");
                    CHECK(requested == "localhost");
                    chain local;
                    local.append("socks5://127.0.0.1:" + port, authentication{no_auth{}});
                    CHECK((co_await http1::async_get(io, url, {}, {.proxy = &local})).body == "/shared");
                    CHECK((requested == "::1" || requested == "127.0.0.1"));
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_TLS
TEST_CASE("HTTPS CONNECT over a SOCKS hop verifies proxy identity and preserves tunnel read-ahead")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            auto https = tcp::listen(io, {"127.0.0.1", 0});
            auto certs = pace::test::certificates();
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            chain path(
                {proxy_url(socks.local_endpoint()),
                 "https://a:b@localhost:" + std::to_string(https.local_endpoint().port)}
            );
            path.trust = &trust;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks));
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto secure = co_await tls::accept(co_await https.accept(), security);
                            std::string head;
                            while (!head.ends_with("\r\n\r\n"))
                            {
                                head += text_of(co_await pace::read_exact(secure, 1));
                            }
                            CHECK(head.starts_with("CONNECT [2001:db8::1]:443 HTTP/1.1\r\n"));
                            CHECK(head.find("Proxy-Authorization: Basic YTpi\r\n") != std::string::npos);
                            co_await pace::write(secure, "HTTP/1.1 200 OK\r\n\r\nhello");
                        }
                    );
                    auto socket = co_await tcp::connect("2001:db8::1", 443, {.proxy = path});
                    CHECK(text_of(co_await pace::read_exact(socket, 5)) == "hello");
                    group.cancel();
                }
            );
        }
    );
}

#if defined(__linux__)
struct captured_tls_transport
{
    tcp::stream socket;
    std::string& record;
    bool& capture;

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        return socket.read_some(bytes);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        if (capture)
        {
            record.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
        else
        {
            co_await socket.write_all(bytes);
        }
    }

    io_context& context() const noexcept
    {
        return socket.context();
    }

    void close() noexcept
    {
        socket.close();
    }

    task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }
};

TEST_CASE("cancelling TLS over SOCKS preserves ciphertext already arriving on io_uring")
{
    auto exercise = [](io_context& io) -> task<void>
    {
        if (io.backend() != io_backend::io_uring)
        {
            co_return;
        }
        auto socks = tcp::listen(io, {"127.0.0.1", 0});
        auto certs = pace::test::certificates();
        tls::config security,
            trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
        tls::use_certificate_chain(
            security,
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        tls::load_verify_file(trust, (certs / "ca.pem").string());
        chain path({proxy_url(socks.local_endpoint())});
        channel<bool> staged(io, 1), finished(io, 1);
        std::string wire;
        bool capture = false;
        native_socket_type peer = invalid_socket;
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(
                    [&]() -> task<void>
                    {
                        auto socket = co_await socks.accept();
                        CHECK(text_of(co_await socket.read_exact(3)) == std::string{5, 1, 0});
                        co_await pace::write(socket, std::string{5, 0});
                        CHECK(decode_request(co_await socket.read_exact(10)).cmd == command::connect);
                        co_await pace::write(socket, encode_reply(reply::success, {"127.0.0.1", 443}));
                        peer = socket.native_handle();
                        tls::stream server(captured_tls_transport{std::move(socket), wire, capture}, security);
                        co_await server.handshake();
                        capture = true;
                        co_await pace::write(server, "first application record");
                        co_await staged.send(true);
                        (void)co_await finished.receive();
                    }
                );
                auto tunnel = co_await path.connect({"127.0.0.1", 443});
                tls::stream client(std::move(tunnel), trust, tls::role::client);
                co_await client.handshake("localhost");
                REQUIRE(co_await staged.receive());
                REQUIRE_FALSE(wire.empty());
                cancellation_source stop_read, deliver_bytes;
                auto deliver = io.on_cancel(
                    deliver_bytes.token(),
                    [&](std::error_code)
                    {
                        // Send while the reactor dispatches cancellations, before it reaps socket CQEs.
                        REQUIRE(::send(peer, wire.data(), wire.size(), MSG_NOSIGNAL) == std::ssize(wire));
                        stop_read.request_cancellation();
                    }
                );
                auto timer = io.call_after(5ms, [&] { deliver_bytes.request_cancellation(); });
                std::array<std::byte, 128> bytes{};
                const auto read = [&] { return client.read_some(bytes); };
                auto cancelled = co_await as_result(with_cancellation(stop_read.token(), read));
                REQUIRE_FALSE(cancelled);
                CHECK(cancelled.error() == std::errc::operation_canceled);
                REQUIRE(client.is_open());
                CHECK(text_of(co_await pace::read_exact(client, 24)) == "first application record");
                co_await finished.send(true);
            }
        );
    };
    pace::run([&](io_context& io) { return with_deadline(deadline::after(2s), exercise(io)); });
}
#endif

TEST_CASE("origin TLS verifies its own identity over HTTP CONNECT")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            chain route({"http://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            auto certs = pace::test::certificates();
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto socket = co_await listener.accept();
                            std::string head;
                            while (!head.ends_with("\r\n\r\n"))
                            {
                                head += text_of(co_await socket.read_exact(1));
                            }
                            CHECK(head.starts_with("CONNECT localhost:443 HTTP/1.1\r\n"));
                            co_await pace::write(socket, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\n");
                            auto server = co_await tls::accept(std::move(socket), security);
                            co_await pace::write(server, "origin");
                        }
                    );
                    auto client = co_await tls::connect(
                        {"localhost", 443},
                        "localhost",
                        {.proxy = route, .client = {.tls = &trust}}
                    );
                    CHECK(text_of(co_await pace::read_exact(client, 6)) == "origin");
                }
            );
        }
    );
}

#endif
#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP/2 URL clients use the selected SOCKS5 route")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint())});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands()));
                    (void)group.spawn(http2::serve(origin, http::make_handler([] { return http::text("h2"); })));
                    auto response = co_await http2::async_get(
                        io,
                        "http://localhost:" + std::to_string(origin.local_endpoint().port),
                        {},
                        {.proxy = &path}
                    );
                    CHECK(response.body == "h2");
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_HTTP3
TEST_CASE("HTTP/3 verifies the origin over a multihop SOCKS5 UDP route")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint()), proxy_url(listener.local_endpoint())});
            auto certs = pace::test::certificates();
            tls::config security, trust;
            security.identity = pace::crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h3"};
            trust.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            trust.alpn = {"h3"};
            quic::listener origin(io, {"127.0.0.1", 0}, security);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands()));
                    (void)group.spawn(http3::serve(origin, http::make_handler([] { return http::text("h3"); })));
                    auto response = co_await http3::async_get(
                        io,
                        trust,
                        "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port),
                        {},
                        {.proxy = &path}
                    );
                    CHECK(response.body == "h3");
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("WebSocket upgrades and exchanges messages through a SOCKS5 chain")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint())});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, all_commands()));
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto socket = co_await websocket::accept(co_await origin.accept());
                            co_await socket.send_text("hello");
                        }
                    );
                    auto client = co_await websocket::connect(origin.local_endpoint(), "localhost", {.proxy = path});
                    auto message = co_await client.receive();
                    REQUIRE(message);
                    CHECK(ws_text(*message) == "hello");
                    group.cancel();
                }
            );
        }
    );
}
#endif
} // namespace
