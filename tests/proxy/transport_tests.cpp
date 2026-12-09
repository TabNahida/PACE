// SOCKS5 and HTTP CONNECT client handshakes over a caller's transport, and UDP associations over a caller's datagram
// path (GitHub issue #48).
#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace
{
using namespace pace;
using namespace pace::proxy;
using namespace pace::proxy::socks5::wire;
using namespace std::chrono_literals;

static_assert(datagram_transport<udp_association, address>);
static_assert(datagram_transport<udp_path, address>);
static_assert(!datagram_transport<udp_path, udp::endpoint>);
static_assert(std::is_constructible_v<any_datagram_transport<address>, udp_association&&>);
// Only an any_stream selects the adopting constructor, so a proxy::stream stays a byte_stream any_stream can hold.
static_assert(std::is_constructible_v<proxy::stream, any_stream>);
static_assert(!std::is_constructible_v<proxy::stream, udp::socket>);
static_assert(std::is_constructible_v<any_stream, proxy::stream&&>);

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

server_options with_udp(server_options options = {})
{
    options.allowed_commands = {command::connect, command::udp_associate};
    return options;
}

task<void> echo_once(tcp::listener& listener)
{
    auto peer = co_await listener.accept();
    std::array<std::byte, 64> buffer{};
    const auto size = co_await peer.read_some(buffer);
    co_await peer.write_all(std::span(buffer).first(size));
    co_await peer.shutdown_write();
}

TEST_CASE("SOCKS5 runs over a caller's TCP stream and over another SOCKS tunnel")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto first = tcp::listen(io, {"127.0.0.1", 0});
            auto second = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            const address target = proxy_address(origin.local_endpoint());
            password_method passwords;
            passwords.verify = [](const password_request& request)
            { return request.login.username == "user" && request.login.password == "secret"; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(first, server_options{}));
                    (void)group.spawn(serve(second, server_options{}, authentication{passwords}));

                    // A TCP stream the caller connected, without authentication.
                    (void)group.spawn(echo_once(origin));
                    auto socket = co_await tcp::connect(first.local_endpoint(), {.context = &io});
                    auto direct = co_await open(std::move(socket), command::connect, target);
                    CHECK(direct.transport.remote_endpoint().port == first.local_endpoint().port);
                    CHECK(direct.transport.supports_concurrent_io());
                    co_await pace::write(direct.transport, "direct");
                    CHECK(text_of(co_await pace::read_exact(direct.transport, 6)) == "direct");

                    // SOCKS over a SOCKS tunnel, with a password at the inner server.
                    (void)group.spawn(echo_once(origin));
                    auto hop = co_await open(
                        proxy_address(first.local_endpoint()),
                        command::connect,
                        proxy_address(second.local_endpoint())
                    );
                    auto nested = co_await open(
                        std::move(hop.transport),
                        command::connect,
                        target,
                        authentication{password_method{{"user", "secret"}, {}}}
                    );
                    // The tunnel's endpoints are unknown: it is not a TCP connection to the server.
                    CHECK(nested.transport.remote_endpoint().address.empty());
                    co_await pace::write(nested.transport, "nested");
                    CHECK(text_of(co_await pace::read_exact(nested.transport, 6)) == "nested");

                    // A wrong password is answered with status 1 and maps to reply::denied.
                    auto refused = co_await open(
                        proxy_address(first.local_endpoint()),
                        command::connect,
                        proxy_address(second.local_endpoint())
                    );
                    const auto denied = co_await as_result(open(
                        std::move(refused.transport),
                        command::connect,
                        target,
                        authentication{password_method{{"user", "wrong"}, {}}}
                    ));
                    CHECK(denied.error() == reply::denied);

                    // Failure replies map to their error codes: a closed port, and a command the server refuses.
                    tcp::endpoint closed;
                    {
                        auto unused = tcp::listen(io, {"127.0.0.1", 0});
                        closed = unused.local_endpoint();
                    }
                    auto again = co_await tcp::connect(first.local_endpoint(), {.context = &io});
                    const auto unreachable =
                        co_await as_result(open(std::move(again), command::connect, proxy_address(closed)));
                    CHECK(unreachable.error() == reply::connection_refused);
                    auto bind = co_await tcp::connect(first.local_endpoint(), {.context = &io});
                    const auto unsupported = co_await as_result(open(std::move(bind), command::bind, target));
                    CHECK(unsupported.error() == reply::command_unsupported);
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("TLS over a SOCKS tunnel opened on a caller's stream survives a cancelled read")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            auto certs = pace::test::certificates();
            tls::config security;
            tls::config trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            tls::load_verify_file(trust, (certs / "ca.pem").string());
            channel<bool> waited(io, 1);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks, server_options{}));
                    auto served = group.spawn(
                        [&]() -> task<void>
                        {
                            auto server = co_await tls::accept(co_await origin.accept(), security);
                            (void)co_await waited.receive();
                            co_await pace::write(server, "after");
                            std::array<std::byte, 1> eof{};
                            (void)co_await as_result(server.read_some(eof));
                        }
                    );
                    auto socket = co_await tcp::connect(socks.local_endpoint(), {.context = &io});
                    auto tunnel =
                        co_await open(std::move(socket), command::connect, proxy_address(origin.local_endpoint()));
                    co_await tunnel.transport.start_tls("localhost", &trust);
                    CHECK(tunnel.transport.selected_protocol().empty());
                    // A read cancelled while waiting for input leaves the TLS layer and the tunnel usable.
                    std::array<std::byte, 16> bytes{};
                    cancellation_source stop;
                    auto timer = io.call_after(20ms, [&] { stop.request_cancellation(); });
                    const auto read = [&] { return tunnel.transport.read_some(bytes); };
                    const auto cancelled = co_await as_result(with_cancellation(stop.token(), read));
                    CHECK(cancelled.error() == std::errc::operation_canceled);
                    REQUIRE(tunnel.transport.is_open());
                    co_await waited.send(true);
                    CHECK(text_of(co_await pace::read_exact(tunnel.transport, 5)) == "after");
                    tunnel.transport.close();
                    co_await std::move(served);
                    group.cancel();
                }
            );
        }
    );
}
#endif

task<void> read_http_head(tcp::stream& peer, std::string& head)
{
    head = text_of(co_await peer.read_exact(4));
    while (!head.ends_with("\r\n\r\n"))
    {
        head += text_of(co_await peer.read_exact(1));
    }
}

TEST_CASE("HTTP CONNECT runs over a caller's stream and replays bytes past the response head")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            std::string request;
            auto answer = [&](std::string wire) -> task<void>
            {
                auto peer = co_await listener.accept();
                co_await read_http_head(peer, request);
                co_await pace::write(peer, std::move(wire));
                // Keep the connection until the client is done with it.
                std::array<std::byte, 16> rest{};
                (void)co_await as_result(peer.read_some(rest));
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks, server_options{}));
                    const address target{"example.com", 443};

                    // Over a caller's TCP stream: an interim response, then 200 and tunnel bytes in the same write.
                    (void)group.spawn(answer("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nX: y\r\n\r\nearly"));
                    auto socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    auto tunnel = co_await http_connect(std::move(socket), target, credentials{"user", "pass"});
                    CHECK(request.starts_with("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n"));
                    CHECK(request.find("Proxy-Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos);
                    CHECK(text_of(co_await pace::read_exact(tunnel, 5)) == "early");
                    CHECK(tunnel.remote_endpoint().port == listener.local_endpoint().port);
                    tunnel.close();

                    // Over a SOCKS tunnel, to an IPv6 literal, without credentials.
                    (void)group.spawn(answer("HTTP/1.0 200\r\n\r\nz"));
                    auto hop = co_await open(
                        proxy_address(socks.local_endpoint()),
                        command::connect,
                        proxy_address(listener.local_endpoint())
                    );
                    auto through = co_await http_connect(std::move(hop.transport), {"2001:db8::1", 8443});
                    CHECK(request.starts_with("CONNECT [2001:db8::1]:8443 HTTP/1.1\r\n"));
                    CHECK(request.find("Proxy-Authorization") == std::string::npos);
                    CHECK(text_of(co_await pace::read_exact(through, 1)) == "z");
                    through.close();

                    // 407 and other final statuses are denials; a malformed head is a protocol error.
                    for (std::string_view status : {"407 Proxy Authentication Required", "502 Bad Gateway"})
                    {
                        (void)group.spawn(answer("HTTP/1.1 " + std::string(status) + "\r\n\r\n"));
                        auto peer = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                        const auto result = co_await as_result(http_connect(std::move(peer), target));
                        CHECK(result.error() == reply::denied);
                    }
                    (void)group.spawn(answer("HTTP/1.1 200OK\r\n\r\n"));
                    auto malformed = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    const auto invalid = co_await as_result(http_connect(std::move(malformed), target));
                    CHECK(invalid.error() == std::errc::protocol_error);

                    // request_timeout bounds the exchange.
                    auto silent_peer = [&]() -> task<void>
                    {
                        auto peer = co_await listener.accept();
                        std::array<std::byte, 256> rest{};
                        while (co_await peer.read_some(rest))
                        {
                        }
                    };
                    (void)group.spawn(silent_peer());
                    auto slow = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    handshake_options quick;
                    quick.request_timeout = 100ms;
                    const auto expired = co_await as_result(http_connect(std::move(slow), target, {}, quick));
                    CHECK(expired.error() == std::errc::timed_out);
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("HTTP CONNECT over a caller's TLS stream that selected h2 uses an HTTP/2 CONNECT")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto certs = pace::test::certificates();
            tls::config security;
            security.alpn = {"h2"};
            tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            tls::config trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            trust.alpn = {"h2", "http/1.1"};
            tls::load_verify_file(trust, (certs / "ca.pem").string());
            std::string authority;
            std::string authorization;
            http::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](http::request request, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    authority = request.target;
                    authorization = request.header("Proxy-Authorization");
                    auto tunnel = co_await writer.accept_tunnel();
                    co_await pace::write(tunnel, "via h2");
                    std::array<std::byte, 1> eof{};
                    (void)co_await as_result(tunnel.read_some(eof));
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto server = co_await tls::accept(co_await listener.accept(), security);
                            co_await http2::serve_connection(std::move(server), routes);
                        }
                    );
                    auto socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    tls::stream secure(std::move(socket), trust, tls::role::client);
                    co_await secure.handshake("localhost");
                    REQUIRE(secure.selected_protocol() == "h2");
                    auto tunnel =
                        co_await http_connect(std::move(secure), {"example.com", 443}, credentials{"user", "pass"});
                    CHECK(text_of(co_await pace::read_exact(tunnel, 6)) == "via h2");
                    CHECK(authority == "example.com:443");
                    CHECK(authorization == "Basic dXNlcjpwYXNz");
                    tunnel.close();
                    group.cancel();
                }
            );
        }
    );
}
#endif

// A SOCKS5 server for one UDP ASSOCIATE: no authentication, and a reply with `bound`. The control connection stays
// with the caller.
task<tcp::stream> accept_associate(tcp::listener& listener, address bound)
{
    auto control = co_await listener.accept();
    std::vector<std::byte> greeting;
    for (auto size = frame_size(phase::greeting, greeting); greeting.size() < size;
         size = frame_size(phase::greeting, greeting))
    {
        const auto more = co_await control.read_exact(size - greeting.size());
        greeting.insert(greeting.end(), more.begin(), more.end());
    }
    co_await pace::write(control, std::vector{std::byte{5}, std::byte{0}});
    std::vector<std::byte> wire;
    for (auto size = frame_size(phase::request, wire); wire.size() < size; size = frame_size(phase::request, wire))
    {
        const auto more = co_await control.read_exact(size - wire.size());
        wire.insert(wire.end(), more.begin(), more.end());
    }
    pace::test::require(decode_request(wire).cmd == command::udp_associate, "UDP ASSOCIATE request");
    co_await pace::write(control, encode_reply(reply::success, bound));
    co_return control;
}

// Opens a UDP ASSOCIATE over `transport` (a new TCP connection to `listener` by default) against accept_associate.
task<std::pair<connection, tcp::stream>> associate_with(
    tcp::listener& listener,
    address bound,
    std::optional<any_stream> transport = std::nullopt
)
{
    co_return co_await with_task_group(
        [&](task_group& group) -> task<std::pair<connection, tcp::stream>>
        {
            auto server = group.spawn(accept_associate(listener, bound));
            if (!transport)
            {
                transport.emplace(co_await tcp::connect(listener.local_endpoint(), {.context = &listener.context()}));
            }
            auto conn = co_await open(std::move(*transport), command::udp_associate, {});
            auto control = co_await std::move(server);
            co_return std::pair{std::move(conn), std::move(control)};
        }
    );
}

struct packet
{
    address peer{};
    std::vector<std::byte> data{};
};

// An application datagram path: what the association sends goes to `sent`, what the test puts in `incoming` is
// received. Closing it closes `incoming`.
class scripted_path
{
public:
    scripted_path(io_context& io, channel<packet> sent, channel<packet> incoming)
        : io_(&io)
        , sent_(std::move(sent))
        , incoming_(std::move(incoming))
    {
    }

    task<std::size_t> send_to(std::span<const std::byte> bytes, const address& peer)
    {
        packet item{peer, {bytes.begin(), bytes.end()}};
        (void)sent_.try_send(std::move(item));
        co_return bytes.size();
    }

    task<received_datagram<address>> receive_from(std::span<std::byte> buffer)
    {
        auto item = co_await incoming_.receive();
        if (!item)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        const auto size = std::min(buffer.size(), item->data.size());
        std::copy_n(item->data.begin(), size, buffer.begin());
        co_return received_datagram<address>{size, std::move(item->peer), size < item->data.size()};
    }

    void close() noexcept
    {
        incoming_.close();
    }

    io_context& context() const noexcept
    {
        return *io_;
    }

private:
    io_context* io_;
    channel<packet> sent_;
    channel<packet> incoming_;
};

TEST_CASE("UDP ASSOCIATE runs over a caller's datagram path to a relay named by a host name")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const address relay{"relay.example", 4000};
            const address target{"192.0.2.7", 53};
            channel<packet> sent(io, 256);
            channel<packet> incoming(io, 256);

            auto [conn, control] = co_await associate_with(listener, relay);
            CHECK(conn.bound == relay);
            auto association = co_await udp_association::attach(std::move(conn), scripted_path(io, sent, incoming));
            CHECK(&association.context() == &io);
            CHECK(association.local_endpoint().address.empty());

            // A send fragments at the MTU; every packet goes to the relay's name as the server sent it.
            const std::string payload(40, 'p');
            CHECK(co_await association.send_to(as_bytes(payload), target, 20) == payload.size());
            reassembler outbound;
            std::optional<datagram> whole;
            while (!whole)
            {
                auto item = co_await sent.receive();
                REQUIRE(item);
                CHECK(item->peer == relay);
                CHECK(item->data.size() <= 20);
                whole = outbound.push(decode_udp(item->data));
            }
            CHECK(whole->target == target);
            CHECK(text_of(whole->data) == payload);

            // Packets from another sender are ignored; fragments from the relay are reassembled.
            auto spoofed = encode_udp(target, as_bytes("spoofed"));
            (void)incoming.try_send(packet{{"relay.example", 4001}, std::move(spoofed.front())});
            const std::string answer(30, 'a');
            for (auto& part : encode_udp(target, as_bytes(answer), 20))
            {
                (void)incoming.try_send(packet{relay, std::move(part)});
            }
            const auto received = co_await association.receive_from();
            CHECK(received.target == target);
            CHECK(text_of(received.data) == answer);

            // receive_from(span) reports truncation.
            (void)incoming.try_send(packet{relay, encode_udp(target, as_bytes("truncated")).front()});
            std::array<std::byte, 5> small{};
            const auto part = co_await association.receive_from(small);
            CHECK(part.size == 5);
            CHECK(part.truncated);
            CHECK(part.sender == target);
            CHECK(text_of(small) == "trunc");

            // Closing the control connection at the server ends the association and closes the path.
            control.close();
            const auto ended = co_await as_result(association.receive_from());
            CHECK(ended.error() == std::errc::operation_canceled);
        }
    );
}

TEST_CASE("a wildcard relay address needs a TCP control connection or the caller's server address")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket relay(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks, server_options{}));

                    // Directly over TCP: 0.0.0.0 means the server's own address.
                    auto [conn, control] = co_await associate_with(listener, {"0.0.0.0", relay.local_endpoint().port});
                    auto association =
                        co_await udp_association::attach(std::move(conn), udp_path(udp::socket(io, {"127.0.0.1", 0})));
                    CHECK(co_await association.send_to(as_bytes("x"), {"192.0.2.1", 9}) == 1);
                    const auto arrived = co_await relay.receive();
                    CHECK(decode_udp(arrived.data).target == address{"192.0.2.1", 9});
                    CHECK(arrived.sender.port == association.local_endpoint().port);

                    // Through a tunnel the server's address is unknown, so the wildcard must be replaced first.
                    auto hop = co_await open(
                        proxy_address(socks.local_endpoint()),
                        command::connect,
                        proxy_address(listener.local_endpoint())
                    );
                    auto [tunnelled, tunnel_control] = co_await associate_with(
                        listener,
                        {"::", relay.local_endpoint().port},
                        std::move(hop.transport)
                    );
                    bool rejected = false;
                    try
                    {
                        (void)co_await udp_association::attach(
                            std::move(tunnelled),
                            udp_path(udp::socket(io, {"127.0.0.1", 0}))
                        );
                    }
                    catch (const std::invalid_argument&)
                    {
                        rejected = true;
                    }
                    CHECK(rejected);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("a udp_path resolves a relay host name and reports its datagrams as coming from the name")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket relay(io, {"127.0.0.1", 0});
            udp::socket stranger(io, {"127.0.0.1", 0});
            const address named{"localhost", relay.local_endpoint().port};

            auto [conn, control] = co_await associate_with(listener, named);
            CHECK(conn.bound == named);
            auto association =
                co_await udp_association::attach(std::move(conn), udp_path(udp::socket(io, {"127.0.0.1", 0})));
            const address target{"192.0.2.9", 7};
            CHECK(co_await association.send_to(as_bytes("hello"), target) == 5);
            // The IPv4 socket asked for an IPv4 address of localhost.
            const auto arrived = co_await relay.receive();
            const auto fragment = decode_udp(arrived.data);
            CHECK(fragment.target == target);
            CHECK(text_of(fragment.data) == "hello");

            // The same packet from another socket on the same host is filtered out; the relay's own reaches the
            // association.
            const auto spoofed = encode_udp(target, as_bytes("spoofed"));
            co_await stranger.send(spoofed.front(), arrived.sender);
            const auto genuine = encode_udp(target, as_bytes("reply"));
            co_await relay.send(genuine.front(), arrived.sender);
            const auto received = co_await association.receive_from();
            CHECK(text_of(received.data) == "reply");
            CHECK(received.target == target);

            // A udp_path on its own: datagrams from a resolved endpoint carry the name, others their address.
            udp_path path(udp::socket(io, {"127.0.0.1", 0}));
            CHECK(co_await path.send_to(as_bytes("ping"), named) == 4);
            const auto ping = co_await relay.receive();
            co_await relay.send(as_bytes("pong"), ping.sender);
            co_await stranger.send(as_bytes("other"), ping.sender);
            std::array<std::byte, 16> buffer{};
            auto first = co_await path.receive_from(buffer);
            CHECK(first.sender == named);
            CHECK(text_of(std::span(buffer).first(first.size)) == "pong");
            auto second = co_await path.receive_from(buffer);
            CHECK(second.sender == address{"127.0.0.1", stranger.local_endpoint().port});
            path.close();
            CHECK_FALSE(path.is_open());
            control.close();
        }
    );
}

TEST_CASE("a UDP association runs over another association to PACE's SOCKS5 server")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto outer_listener = tcp::listen(io, {"127.0.0.1", 0});
            auto inner_listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket echo(io, {"127.0.0.1", 0});
            const address target{"127.0.0.1", echo.local_endpoint().port};
            std::vector<std::uint16_t> outer_destinations;
            bool outer_released = false;
            auto outer = with_udp();
            outer.authorize_endpoint = [&](const access_request& request)
            {
                if (request.cmd == command::udp_associate && request.phase == access_phase::datagram)
                {
                    outer_destinations.push_back(request.target.port);
                }
                return true;
            };
            outer.report = [&](const access_request& request, relay_result, std::error_code)
            {
                if (request.cmd == command::udp_associate)
                {
                    outer_released = true;
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(outer_listener, std::move(outer)));
                    (void)group.spawn(serve(inner_listener, with_udp()));
                    const auto outer_proxy = proxy_address(outer_listener.local_endpoint());
                    const auto inner_proxy = proxy_address(inner_listener.local_endpoint());

                    // [doc:nested-udp-association]
                    // An association with the outer proxy.
                    auto outer_control = co_await open(outer_proxy, command::udp_associate, {});
                    auto outer_udp = co_await udp_association::attach(std::move(outer_control));
                    // The inner proxy's control connection runs through a CONNECT tunnel of the outer proxy...
                    auto hop = co_await open(outer_proxy, command::connect, inner_proxy);
                    auto inner_control = co_await open(std::move(hop.transport), command::udp_associate, {});
                    // ...and its datagrams through the outer association, which the nested one now owns.
                    auto nested = co_await udp_association::attach(std::move(inner_control), std::move(outer_udp));
                    // [doc:end]
                    CHECK(nested.local_endpoint().port != 0);

                    const std::string payload = "nested datagram";
                    CHECK(co_await nested.send_to(as_bytes(payload), target) == payload.size());
                    auto request = co_await with_deadline(deadline::after(2s), echo.receive());
                    CHECK(text_of(request.data) == payload);
                    co_await echo.send(as_bytes("nested reply"), request.sender);
                    auto reply_datagram = co_await with_deadline(deadline::after(2s), nested.receive_from());
                    CHECK(text_of(reply_datagram.data) == "nested reply");
                    CHECK(reply_datagram.target == target);
                    // The outer server only ever saw one destination, the inner server's relay, never the target.
                    REQUIRE(!outer_destinations.empty());
                    for (auto port : outer_destinations)
                    {
                        CHECK(port == outer_destinations.front());
                        CHECK(port != target.port);
                    }

                    // Closing the nested association closes the outer one it owns, and with it the outer control.
                    nested.close();
                    while (!outer_released)
                    {
                        co_await io.yield();
                    }
                    group.cancel();
                }
            );
        }
    );
}
} // namespace
