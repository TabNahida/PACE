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

std::string text_of(std::span<const std::byte> bytes)
{
    return std::string(pace::as_string_view(bytes));
}

address proxy_address(const tcp::endpoint& ep)
{
    return {ep.address, ep.port};
}

// A stream from another layer that forwards to TCP, may forbid a read and a write at once, and counts the times
// they overlapped.
class half_duplex
{
public:
    half_duplex(tcp::stream inner, bool concurrent)
        : inner_(std::move(inner))
        , overlaps_(std::make_shared<std::size_t>(0))
        , busy_(std::make_shared<std::array<bool, 2>>())
        , concurrent_(concurrent)
    {
    }

    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        const auto busy = busy_;
        *overlaps_ += (*busy)[1] ? 1 : 0;
        (*busy)[0] = true;
        const auto count = co_await inner_.read_some(buffer);
        (*busy)[0] = false;
        co_return count;
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        const auto busy = busy_;
        *overlaps_ += (*busy)[0] ? 1 : 0;
        (*busy)[1] = true;
        co_await inner_.write_all(bytes);
        (*busy)[1] = false;
    }

    task<void> shutdown_write()
    {
        return inner_.shutdown_write();
    }

    void close() noexcept
    {
        inner_.close();
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return inner_.context();
    }

    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return concurrent_;
    }

    [[nodiscard]] std::shared_ptr<std::size_t> overlaps() const
    {
        return overlaps_;
    }

private:
    tcp::stream inner_;
    std::shared_ptr<std::size_t> overlaps_;
    std::shared_ptr<std::array<bool, 2>> busy_;
    bool concurrent_;
};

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
                            auto socket = co_await origin.accept();
                            auto server = co_await tls::accept(std::move(socket), security);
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

#ifdef PACE_HAS_HTTP1
TEST_CASE("a SOCKS tunnel over a stream without concurrent I/O reports it, so HTTP/1 runs sequentially")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            auto echo_body = [](http::request request) -> task<http::response>
            { co_return http::response{.body = request.method + " " + request.body}; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks, server_options{}));
                    (void)group.spawn(http1::serve(origin, echo_body));
                    auto socket = co_await tcp::connect(socks.local_endpoint(), {.context = &io});
                    half_duplex layer(std::move(socket), false);
                    const auto overlaps = layer.overlaps();
                    const auto target = proxy_address(origin.local_endpoint());
                    auto tunnel = co_await open(std::move(layer), command::connect, target);
                    CHECK_FALSE(tunnel.transport.supports_concurrent_io());
                    any_stream wrapped(std::move(tunnel.transport));
                    CHECK_FALSE(wrapped.supports_concurrent_io());
                    http1::basic_connection<any_stream> client(std::move(wrapped));
                    const std::string upload(std::size_t{256} * 1024, 'u');
                    http::request request{.method = "POST", .target = "/", .body = upload};
                    request.headers.push_back({"Host", "origin"});
                    const auto response = co_await client.request(request);
                    CHECK(response.body == "POST " + upload);
                    CHECK(*overlaps == 0);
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
                    (void)group.spawn(answer("HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nX: y\r\n\r\nearly"));
                    auto socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    std::optional<credentials> login = credentials{"user", "pass"};
                    http::header_map fields{{"X-Test", "yes"}};
                    auto tunnel = co_await http_connect(std::move(socket), target, login, {}, fields);
                    CHECK(request.find("X-Test: yes\r\n") != std::string::npos);
                    CHECK(request.starts_with("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n"));
                    CHECK(request.find("Proxy-Authorization: Basic dXNlcjpwYXNz\r\n") != std::string::npos);
                    CHECK(text_of(co_await pace::read_exact(tunnel, 5)) == "early");
                    CHECK(tunnel.remote_endpoint().port == listener.local_endpoint().port);
                    tunnel.close();

                    auto split = [&]() -> task<void>
                    {
                        auto peer = co_await listener.accept();
                        co_await read_http_head(peer, request);
                        co_await pace::write(peer, "HTTP/1.1 103 Early Hints\r\n\r");
                        co_await io.sleep_for(5ms);
                        co_await pace::write(peer, "\nHTTP/1.1 200 OK\r\n\r\nonce");
                        co_await peer.shutdown_write();
                    };
                    (void)group.spawn(split());
                    auto split_socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                    auto split_tunnel = co_await http_connect(std::move(split_socket), target);
                    CHECK(text_of(co_await pace::read_exact(split_tunnel, 4)) == "once");
                    std::array<std::byte, 1> tail{};
                    CHECK(co_await split_tunnel.read_some(tail) == 0);

                    // Over a SOCKS tunnel, to an IPv6 literal, without credentials.
                    (void)group.spawn(answer("HTTP/1.0 200\r\n\r\nz"));
                    auto hop = co_await open(
                        proxy_address(socks.local_endpoint()),
                        command::connect,
                        proxy_address(listener.local_endpoint())
                    );
                    const address literal{"2001:db8::1", 8443};
                    auto through = co_await http_connect(std::move(hop.transport), literal);
                    CHECK(request.starts_with("CONNECT [2001:db8::1]:8443 HTTP/1.1\r\n"));
                    CHECK(request.find("Proxy-Authorization") == std::string::npos);
                    CHECK(text_of(co_await pace::read_exact(through, 1)) == "z");
                    through.close();

                    // 407 and other final statuses are denials; a malformed head is a protocol error.
                    for (unsigned status : {403u, 407u, 502u})
                    {
                        (void)group.spawn(answer("HTTP/1.1 " + std::to_string(status) + " Denied\r\n\r\n"));
                        auto peer = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                        try
                        {
                            (void)co_await http_connect(std::move(peer), target);
                            FAIL("refusal accepted");
                        }
                        catch (const connect_refused& e)
                        {
                            CHECK(e.code() == reply::denied);
                            CHECK(e.status() == status);
                        }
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
            std::string extra;
            bool never_index = false;
            http::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](http::request request, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    authority = request.target;
                    authorization = request.header("Proxy-Authorization");
                    extra = request.header("X-Test");
                    for (const auto& field : request.headers)
                    {
                        if (field.name == "x-test")
                        {
                            never_index = field.never_index;
                        }
                    }
                    if (request.target.starts_with("denied-"))
                    {
                        const unsigned status = std::stoul(request.target.substr(7, 3));
                        http::response head{.status = status};
                        co_await writer.start(std::move(head), 0);
                        co_return;
                    }
                    auto tunnel = co_await writer.accept_tunnel();
                    co_await pace::write(tunnel, "via h2");
                    std::array<std::byte, 1> eof{};
                    (void)co_await as_result(tunnel.read_some(eof));
                }
            );
            auto secure_dial = [&](bool concurrent) -> task<tls::stream>
            {
                auto socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                half_duplex layer(std::move(socket), concurrent);
                tls::stream secure(std::move(layer), trust, tls::role::client);
                co_await secure.handshake("localhost");
                co_return secure;
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            for (;;)
                            {
                                auto socket = co_await listener.accept();
                                auto server = co_await tls::accept(std::move(socket), security);
                                // A client that closes its connection abortively ends it with an error.
                                (void)group.spawn(as_result(http2::serve_connection(std::move(server), routes)));
                            }
                        }
                    );
                    auto secure = co_await secure_dial(true);
                    REQUIRE(secure.selected_protocol() == "h2");
                    const address target{"example.com", 443};
                    std::optional<credentials> login = credentials{"user", "pass"};
                    http::header_map fields{{"X-Test", "yes", true}};
                    auto tunnel = co_await http_connect(std::move(secure), target, login, {}, fields);
                    CHECK(extra == "yes");
                    CHECK(never_index);
                    CHECK(text_of(co_await pace::read_exact(tunnel, 6)) == "via h2");
                    CHECK(authority == "example.com:443");
                    CHECK(authorization == "Basic dXNlcjpwYXNz");
                    tunnel.close();

                    // A refused HTTP/2 CONNECT is reply::denied with the status, as over HTTP/1.1.
                    for (const std::string host : {"denied-407.example", "denied-403.example", "denied-502.example"})
                    {
                        auto refused = co_await secure_dial(true);
                        const address denied_target{host, 443};
                        bool denied = false;
                        try
                        {
                            (void)co_await http_connect(std::move(refused), denied_target);
                        }
                        catch (const connect_refused& error)
                        {
                            denied = error.code() == reply::denied && error.status() == std::stoul(host.substr(7, 3));
                        }
                        CHECK(denied);
                    }

                    // HTTP/2 reads frames while it writes, so it needs a transport with concurrent I/O.
                    auto sequential = co_await secure_dial(false);
                    REQUIRE(sequential.selected_protocol() == "h2");
                    CHECK_FALSE(sequential.supports_concurrent_io());
                    const auto refused = co_await as_result(http_connect(std::move(sequential), target));
                    CHECK(refused.error() == std::errc::operation_not_supported);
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

TEST_CASE("UDP ASSOCIATE runs over a caller's datagram path and leaves a relay's host name to the caller")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const address named{"relay.example", 4000};
            const address relay{"198.51.100.4", 4000};
            const address target{"192.0.2.7", 53};
            channel<packet> sent(io, 256);
            channel<packet> incoming(io, 256);

            // A relay named by a host name is not resolved on this host, outside the path's route: it is refused.
            auto [unresolved, unresolved_control] = co_await associate_with(listener, named);
            CHECK(unresolved.bound == named);
            any_datagram_transport<address> refused_path = scripted_path(io, sent, incoming);
            bool refused = false;
            try
            {
                (void)co_await udp_association::attach(std::move(unresolved), std::move(refused_path));
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            CHECK(refused);

            // The caller resolves it under its own policy and sets the address.
            auto [conn, control] = co_await associate_with(listener, named);
            conn.bound.host = relay.host;
            any_datagram_transport<address> path = scripted_path(io, sent, incoming);
            auto association = co_await udp_association::attach(std::move(conn), std::move(path));
            CHECK(&association.context() == &io);
            CHECK(association.local_endpoint().address.empty());

            // A send fragments at the MTU; every packet goes to the relay.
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
            (void)incoming.try_send(packet{{"198.51.100.4", 4001}, std::move(spoofed.front())});
            auto unnamed = encode_udp(target, as_bytes("unnamed"));
            (void)incoming.try_send(packet{named, std::move(unnamed.front())});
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
                    const address wildcard_relay{"0.0.0.0", relay.local_endpoint().port};
                    auto [conn, control] = co_await associate_with(listener, wildcard_relay);
                    any_datagram_transport<address> direct_path = udp_path(udp::socket(io, {"127.0.0.1", 0}));
                    auto association = co_await udp_association::attach(std::move(conn), std::move(direct_path));
                    const address destination{"192.0.2.1", 9};
                    CHECK(co_await association.send_to(as_bytes("x"), destination) == 1);
                    const auto arrived = co_await relay.receive();
                    CHECK(decode_udp(arrived.data).target == address{"192.0.2.1", 9});
                    CHECK(arrived.sender.port == association.local_endpoint().port);

                    // Through a tunnel the server's address is unknown, so the wildcard must be replaced first.
                    auto hop = co_await open(
                        proxy_address(socks.local_endpoint()),
                        command::connect,
                        proxy_address(listener.local_endpoint())
                    );
                    const address any_relay{"::", relay.local_endpoint().port};
                    std::optional<any_stream> through(std::move(hop.transport));
                    auto [tunnelled, tunnel_control] = co_await associate_with(listener, any_relay, std::move(through));
                    any_datagram_transport<address> unused_path = udp_path(udp::socket(io, {"127.0.0.1", 0}));
                    bool rejected = false;
                    try
                    {
                        (void)co_await udp_association::attach(std::move(tunnelled), std::move(unused_path));
                    }
                    catch (const std::invalid_argument&)
                    {
                        rejected = true;
                    }
                    CHECK(rejected);

                    // The socket-based overload refuses it too, rather than resolving an empty host.
                    auto again = co_await open(
                        proxy_address(socks.local_endpoint()),
                        command::connect,
                        proxy_address(listener.local_endpoint())
                    );
                    std::optional<any_stream> second(std::move(again.transport));
                    auto [classic, classic_control] = co_await associate_with(listener, any_relay, std::move(second));
                    bool refused = false;
                    try
                    {
                        (void)co_await udp_association::attach(std::move(classic));
                    }
                    catch (const std::invalid_argument&)
                    {
                        refused = true;
                    }
                    CHECK(refused);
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
            any_datagram_transport<address> socket_path = udp_path(udp::socket(io, {"127.0.0.1", 0}));
            auto association = co_await udp_association::attach(std::move(conn), std::move(socket_path));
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

TEST_CASE("an association over another association reaches a named relay the caller resolved")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto outer_listener = tcp::listen(io, {"127.0.0.1", 0});
            auto inner_listener = tcp::listen(io, {"127.0.0.1", 0});
            // localhost resolves to ::1 first: the inner relay listens there, and so does a stranger.
            udp::socket relay(io, {"::1", 0});
            udp::socket stranger(io, {"::1", 0});
            const address named{"localhost", relay.local_endpoint().port};
            const address target{"192.0.2.10", 5353};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(outer_listener, with_udp()));
                    const auto outer_proxy = proxy_address(outer_listener.local_endpoint());
                    auto outer_control = co_await open(outer_proxy, command::udp_associate, {});
                    auto outer_udp = co_await udp_association::attach(std::move(outer_control));
                    auto hop =
                        co_await open(outer_proxy, command::connect, proxy_address(inner_listener.local_endpoint()));
                    std::optional<any_stream> through(std::move(hop.transport));
                    auto [inner_control, control] = co_await associate_with(inner_listener, named, std::move(through));
                    CHECK(inner_control.bound == named);
                    // The caller's policy resolves the name (here on this host); the outer server reports replies
                    // under the address it sent to.
                    std::string host = named.host;
                    auto resolved = co_await dns::async_resolve(io, std::move(host));
                    REQUIRE(!resolved.addresses.empty());
                    inner_control.bound.host = resolved.addresses.front().text;
                    any_datagram_transport<address> path = std::move(outer_udp);
                    auto nested = co_await udp_association::attach(std::move(inner_control), std::move(path));

                    CHECK(co_await nested.send_to(as_bytes("question"), target) == 8);
                    const auto arrived = co_await with_deadline(deadline::after(2s), relay.receive());
                    const auto fragment = decode_udp(arrived.data);
                    CHECK(fragment.target == target);
                    CHECK(text_of(fragment.data) == "question");
                    // The outer server reports replies with the numeric source it saw; only the relay's are kept.
                    const auto spoofed = encode_udp(target, as_bytes("spoofed"));
                    co_await stranger.send(spoofed.front(), arrived.sender);
                    const auto answer = encode_udp(target, as_bytes("answer"));
                    co_await relay.send(answer.front(), arrived.sender);
                    const auto received = co_await with_deadline(deadline::after(2s), nested.receive_from());
                    CHECK(received.target == target);
                    CHECK(text_of(received.data) == "answer");
                    nested.close();
                    control.close();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("CONNECT rejects application framing, authority and invalid fields before writing")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const std::vector<http::header_field> invalid{
                {"Host", "host"},
                {":authority", "host"},
                {"cOnTenT-leNgTh", "1"},
                {"Connection", "close"},
                {"Transfer-Encoding", "chunked"},
                {"Proxy-Authorization", "Basic x"},
                {"Bad Name", "yes"},
                {"X-Test", "yes\r\nOther: value"},
                {"TE", "trailers"},
                {"Trailer", "secret"},
                {"X", " bad"}
            };
            for (const auto& field : invalid)
            {
                auto socket = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                auto peer = co_await listener.accept();
                const address target{"example.com", 443};
                http::header_map extras{field};
                CHECK_THROWS_AS(
                    (void)co_await http_connect(std::move(socket), target, {}, {}, extras),
                    std::invalid_argument
                );
                std::array<std::byte, 1> byte{};
                CHECK(co_await peer.read_some(byte) == 0);
            }
        }
    );
}

TEST_CASE("UDP ASSOCIATE uses the authorized detour name and authenticates full outer reply endpoints")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const address named{"relay.example", 5300}, allowed{"198.51.100.6", 5300};
            const udp_relay_route route{named, {allowed}};
            for (bool wildcard : {false, true})
            {
                channel<packet> sent(io, 32), incoming(io, 32);
                const address reply_address = wildcard ? address{"0.0.0.0", 5300} : named;
                auto peer = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                half_duplex detour(std::move(peer), true);
                auto [conn, control] = co_await associate_with(listener, reply_address, any_stream(std::move(detour)));
                REQUIRE(conn.transport.remote_endpoint().address.empty());
                auto assoc =
                    co_await udp_association::attach(std::move(conn), scripted_path(io, sent, incoming), route);
                const std::array<address, 2> targets{{{"192.0.2.8", 53}, {"inner.example", 123}}};
                for (auto& target : targets)
                {
                    const std::string payload(75, 'p');
                    CHECK(co_await assoc.send_to(as_bytes(payload), target, 36) == payload.size());
                    (void)incoming.try_send(
                        packet{{"198.51.100.7", 5300}, encode_udp(target, as_bytes("wrong ip")).front()}
                    );
                    (void)incoming.try_send(
                        packet{{allowed.host, 5301}, encode_udp(target, as_bytes("wrong port")).front()}
                    );
                    (void)incoming.try_send(packet{named, encode_udp(target, as_bytes("unverified name")).front()});
                    int fragments = 0;
                    while (auto item = sent.try_receive())
                    {
                        REQUIRE(item->peer == named);
                        ++fragments;
                        (void)incoming.try_send(packet{allowed, std::move(item->data)});
                    }
                    CHECK(fragments > 1);
                    auto answer = co_await with_deadline(deadline::after(1s), assoc.receive_from());
                    CHECK(answer.target == target);
                    CHECK(text_of(answer.data) == payload);
                }
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto wait = group.spawn(as_result(assoc.receive_from()));
                        co_await io.yield();
                        control.close();
                        auto ended = co_await std::move(wait);
                        CHECK(ended.error() == std::errc::operation_canceled);
                        CHECK(incoming.closed());
                    }
                );
            }
            const std::vector<udp_relay_route> invalid{
                {named, {}},
                {named, {{"0.0.0.0", 5300}}},
                {named, {{allowed.host, 0}}},
                {named, {named}},
                {{"other.example", 5300}, {allowed}},
                {{named.host, 5301}, {allowed}}
            };
            for (const auto& bad : invalid)
            {
                auto [conn, control] = co_await associate_with(listener, named);
                channel<packet> sent(io, 1), incoming(io, 1);
                CHECK_THROWS_AS(
                    (void)co_await udp_association::attach(std::move(conn), scripted_path(io, sent, incoming), bad),
                    std::invalid_argument
                );
                CHECK(incoming.closed());
                std::array<std::byte, 1> end{};
                CHECK(co_await control.read_some(end) == 0);
            }
        }
    );
}

TEST_CASE("a route-bound path can attest the name without exposing DNS and setup cancellation releases both sides")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const address relay{"remote.example", 5300};
            const udp_relay_route bound{.relay = relay, .path_verifies_name = true};
            for (bool cancel : {false, true})
            {
                auto [conn, control] = co_await associate_with(listener, relay);
                channel<packet> sent(io, 2), incoming(io, 2);
                auto work = udp_association::attach(std::move(conn), scripted_path(io, sent, incoming), bound);
                if (cancel)
                {
                    cancellation_source stop;
                    stop.request_cancellation();
                    const auto result = co_await as_result(with_cancellation(stop.token(), std::move(work)));
                    CHECK(result.error() == std::errc::operation_canceled);
                    CHECK(incoming.closed());
                    std::array<std::byte, 1> end{};
                    CHECK(co_await control.read_some(end) == 0);
                }
                else
                {
                    auto association = co_await std::move(work);
                    const address target{"site.example", 443};
                    (void)incoming.try_send(
                        packet{{"unrelated.example", 5300}, encode_udp(target, as_bytes("wrong")).front()}
                    );
                    (void)incoming.try_send(packet{relay, encode_udp(target, as_bytes("verified")).front()});
                    const auto result = co_await with_deadline(deadline::after(1s), association.receive_from());
                    CHECK(text_of(result.data) == "verified");
                }
            }
        }
    );
}
} // namespace
