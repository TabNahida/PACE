// The minimal custom implementation of every customization point, as docs/reference/customization-points.md shows
// them. Each region between `// [doc:NAME]` and `// [doc:end]` is copied verbatim into that page;
// scripts/check_snippets.py fails when the two differ. The test cases run the examples where a run is meaningful.
#include <pace/http.hpp>
#include <pace/net.hpp>
#include <pace/runtime.hpp>
#include <pace/runtime/task_group.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
#endif
#ifdef PACE_HAS_QUIC
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy.hpp>
#endif
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;

// [doc:byte-stream]
// A byte stream that counts the bytes it carries; it works with pace::write, pace::read_exact, pace::relay and
// tls::stream like the built-in streams.
class counted_stream
{
public:
    explicit counted_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        const auto count = co_await inner_.read_some(buffer);
        received_ += count;
        co_return count;
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        sent_ += bytes.size();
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

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::tcp::stream inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};

// [doc:end]

static_assert(pace::byte_stream<counted_stream>);

// [doc:relay-observer]
// Lets a relay forward at most `limit` bytes in total, then fails the transfer.
struct byte_budget
{
    std::size_t limit = 0;

    pace::task<void> before_write(pace::relay_direction, std::size_t bytes)
    {
        if (bytes > limit)
        {
            throw std::system_error(std::make_error_code(std::errc::file_too_large), "relay budget exhausted");
        }
        limit -= bytes;
        co_return;
    }
};

// [doc:end]

static_assert(pace::relay_observer<byte_budget>);

// [doc:datagram-transport]
// A UDP path that counts the datagrams it carries; any_datagram_transport<udp::endpoint> holds it like a udp::socket.
class counted_path
{
public:
    explicit counted_path(pace::udp::socket inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, pace::udp::endpoint peer)
    {
        ++sent_;
        return inner_.send_to(bytes, std::move(peer));
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        auto datagram = co_await inner_.receive_from(buffer);
        ++received_;
        co_return datagram;
    }

    void close() noexcept
    {
        inner_.close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::udp::socket inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};

// [doc:end]

static_assert(pace::datagram_transport<counted_path, pace::udp::endpoint>);

// Two connected TCP streams on the current context.
pace::task<std::pair<pace::tcp::stream, pace::tcp::stream>> connected_pair()
{
    auto listener = pace::tcp::listen(pace::this_context(), {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint());
    auto server = co_await listener.accept();
    co_return std::pair{std::move(client), std::move(server)};
}

// [doc:http-handlers]
// The four kinds of handler, registered on one router.
struct health_check // A service: anything with a const as_handler() returning http::handler.
{
    pace::http::handler as_handler() const
    {
        return pace::http::make_handler([] { return pace::http::text("ok\n"); });
    }
};

pace::http::router make_routes()
{
    pace::http::router routes;
    // Buffered: takes the request (or nothing) and returns a response...
    routes.get(
        "/hello",
        [](const pace::http::request& incoming) { return pace::http::text("hello " + incoming.target); }
    );
    // ...or a task<response>, to wait for something first.
    routes.get(
        "/later",
        [](pace::http::request) -> pace::task<pace::http::response>
        {
            co_await pace::sleep_for(1ms);
            co_return pace::http::text("later\n");
        }
    );
    // Streaming: runs as soon as the head arrives, reads the body in chunks and writes the response.
    routes.post(
        "/upper",
        [](pace::http::request, pace::http::body_reader& body, pace::http::body_writer& out) -> pace::task<void>
        {
            co_await out.start({.status = 200});
            for (auto chunk = co_await body.read(); !chunk.empty(); chunk = co_await body.read())
            {
                std::ranges::transform(chunk, chunk.begin(), [](unsigned char c) { return std::toupper(c); });
                co_await out.write(chunk);
            }
        }
    );
    routes.mount("/health", health_check{});
    return routes;
}

// [doc:end]

#ifdef PACE_HAS_QUIC
namespace quic = pace::quic;

// [doc:quic-congestion]
// A fixed window and pacing rate, for a link whose capacity is known in advance.
struct fixed_window
{
    std::uint64_t window = 64 * 1200;
    std::uint64_t rate = 12'500'000; // Bytes per second: 100 Mbit/s.

    void on_packet_sent(const quic::cc::sample&)
    {
    }

    void on_ack(const quic::cc::sample&)
    {
    }

    void on_loss(const quic::cc::sample&)
    {
    }

    void on_persistent_congestion(const quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return window;
    }

    std::uint64_t pacing_rate() const
    {
        return rate;
    }
};

// [doc:end]

// [doc:quic-transform]
// Masks every datagram with one byte. Both ends must use the same transform.
struct xor_mask
{
    std::byte key{0x5a};

    bool encode(std::vector<std::byte>& datagram) const
    {
        for (auto& byte : datagram)
        {
            byte ^= key;
        }
        return true;
    }

    bool decode(std::vector<std::byte>& datagram) const
    {
        return encode(datagram);
    }
};

// [doc:end]

// [doc:quic-port]
// A UDP socket that counts the datagrams a connection sends through it.
struct counted_socket
{
    static inline std::atomic<std::size_t> sent{0};
    pace::udp::socket socket;

    counted_socket(pace::io_context& io, pace::udp::endpoint local)
        : socket(io, std::move(local))
    {
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        return socket.receive_from(buffer);
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> data, pace::udp::endpoint peer)
    {
        ++sent;
        return socket.send_to(data, std::move(peer));
    }

    pace::udp::endpoint local_endpoint() const
    {
        return socket.local_endpoint();
    }

    void close()
    {
        socket.close();
    }
};

// [doc:end]

// [doc:quic-connection-id]
// 8-byte connection IDs whose first byte names this server, for a load balancer that routes on it.
struct server_tagged_ids
{
    std::byte server{0x07};

    std::vector<std::byte> operator()() const
    {
        std::vector<std::byte> id(8);
        pace::crypto::random_bytes(std::span(id).subspan(1));
        id.front() = server;
        return id;
    }
};

// [doc:end]

// [doc:quic-path-policy]
// Accepts new paths only from loopback peers; keeps path::standard's other hooks.
struct loopback_paths : quic::path::standard
{
    bool accept(const pace::udp::endpoint&, const pace::udp::endpoint& remote) const
    {
        return remote.address == "127.0.0.1" || remote.address == "::1";
    }
};

// [doc:end]

// [doc:quic-scheduler]
// Sends on the lowest-numbered path that is not a backup, else on the first candidate.
struct primary_first
{
    std::uint32_t operator()(std::span<const quic::sched::path_candidate> paths) const
    {
        const auto primary = std::ranges::find_if(paths, [](const auto& path) { return !path.backup; });
        return primary != paths.end() ? primary->id : paths.front().id;
    }
};

// [doc:end]

// [doc:quic-tracer]
// Counts the datagrams of every connection that uses it.
struct datagram_counter
{
    static inline std::atomic<std::size_t> outgoing{0}, incoming{0};

    void packet(bool sent, std::size_t)
    {
        ++(sent ? outgoing : incoming);
    }
};

// [doc:end]

// [doc:quic-policy-set]
// A policy set replaces the members it names and inherits the rest from default_policies.
struct custom_policies : quic::default_policies
{
    using congestion_control = fixed_window;
    using packet_transform = xor_mask;
    using packet_io = counted_socket;
    using connection_id = server_tagged_ids;
    using path_control = loopback_paths;
    using scheduler = primary_first;
    using tracer = datagram_counter;
};

// [doc:end]

static_assert(quic::policy_set<custom_policies>);
#endif

#ifdef PACE_HAS_PROXY
namespace proxy = pace::proxy;

// [doc:socks-method]
// A private SOCKS5 method (0x80): the client sends a length-prefixed token, the server answers 0 to accept it.
struct token_method
{
    static constexpr std::uint8_t id = 0x80;
    std::string token;

    pace::task<std::string> authenticate(proxy::stream& conn, proxy::role as, std::size_t maximum) const
    {
        if (as == proxy::role::client)
        {
            std::vector<std::byte> frame{static_cast<std::byte>(token.size())};
            const auto text = pace::as_bytes(token);
            frame.insert(frame.end(), text.begin(), text.end());
            co_await pace::write(conn, std::move(frame));
            const auto answer = co_await pace::read_exact(conn, 1);
            if (answer[0] != std::byte{0})
            {
                throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
            }
            co_return std::string{};
        }
        const auto size = std::to_integer<std::size_t>((co_await pace::read_exact(conn, 1))[0]);
        const auto offered = co_await pace::read_exact(conn, std::min(size, maximum));
        const bool accepted = pace::as_string_view(offered) == token;
        co_await pace::write(conn, std::vector<std::byte>{static_cast<std::byte>(accepted ? 0 : 1)});
        if (!accepted)
        {
            throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
        }
        co_return "token-user"; // The authenticated identity.
    }
};

// [doc:end]

static_assert(proxy::authentication_method<token_method>);

// [doc:socks-policy]
// A whole policy that counts negotiations around authentication<token_method>.
struct counted_authentication
{
    static constexpr bool requires_authentication = true; // Every peer must present the token.
    proxy::authentication<token_method> inner;
    std::shared_ptr<std::atomic<unsigned>> negotiations = std::make_shared<std::atomic<unsigned>>(0);

    pace::task<std::string> negotiate(
        proxy::stream& conn,
        proxy::role as,
        proxy::handshake_options options,
        proxy::command cmd
    ) const
    {
        ++*negotiations;
        co_return co_await inner.negotiate(conn, as, options, cmd);
    }
};

// [doc:end]

static_assert(proxy::authentication_policy<counted_authentication>);

// [doc:policy-callback]
// An authorization callback may answer at once or, as here, as a coroutine.
proxy::server_options loopback_only_options()
{
    proxy::server_options options;
    options.authorize = [](const proxy::access_request& request) -> pace::task<proxy::access_decision>
    {
        co_await pace::this_context().yield(); // A database or rate limiter could be consulted here.
        co_return proxy::access_decision{.allow = request.target.host == "127.0.0.1"};
    };
    return options;
}

// [doc:end]
#endif

#ifdef PACE_HAS_TLS
// [doc:tls-callbacks]
// TLS callbacks: the server picks its certificate per SNI name; the client accepts exactly one leaf certificate.
pace::tls::config server_config(std::shared_ptr<const pace::crypto::credentials> localhost)
{
    pace::tls::config config;
    config.select_identity = [localhost](std::string_view server_name, std::span<const std::byte>)
    {
        return server_name == "localhost" ? localhost : nullptr; // Null rejects the handshake.
    };
    return config;
}

pace::tls::config client_config(std::vector<std::byte> expected_leaf)
{
    pace::tls::config config;
    config.verify_peer = [expected_leaf](const pace::crypto::certificate_chain& chain)
    { return !chain.empty() && chain.front() == expected_leaf; };
    return config;
}

// [doc:end]

// [doc:ech-route]
// The route of a split-mode ECH frontend: one backend per inner server name.
auto ech_route = [](const pace::tls::ech_route& route) -> pace::task<pace::tcp::stream>
{
    const std::uint16_t port = route.server_name == "private.example" ? 9443 : 8443;
    co_return co_await pace::tcp::connect({"127.0.0.1", port});
};

// [doc:end]

// Compiled, not run: a split-mode frontend needs ECH keys and backends.
[[maybe_unused]] pace::task<pace::relay_result> ech_frontend(pace::tcp::stream client, pace::tls::ech_keys keys)
{
    return pace::tls::serve_ech_frontend(std::move(client), std::move(keys), ech_route);
}
#endif
} // namespace

TEST_CASE("a custom byte stream works with the stream helpers and a relay observer bounds a relay")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto [left, left_peer] = co_await connected_pair();
            auto [right, right_peer] = co_await connected_pair();
            counted_stream a(std::move(left_peer));
            counted_stream b(std::move(right_peer));
            std::error_code failure;
            try
            {
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::relay(a, b, {}, byte_budget{.limit = 5}));
                        co_await pace::write(left, std::string("hello"));
                        std::array<std::byte, 5> echoed{};
                        co_await pace::read_exact(right, echoed);
                        CHECK(pace::as_string_view(echoed) == "hello");
                        co_await pace::write(left, std::string("!")); // Over the budget: the relay fails.
                    }
                );
            }
            catch (const std::system_error& error)
            {
                failure = error.code();
            }
            CHECK(failure == std::errc::file_too_large);
            CHECK(a.received() >= 5);
            CHECK(b.sent() == 5);
        }
    );
}

TEST_CASE("a custom datagram transport carries datagrams inside an any_datagram_transport")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto peer = pace::udp::bind({"127.0.0.1", 0});
            auto socket = pace::udp::bind({"127.0.0.1", 0});
            const auto local = socket.local_endpoint();
            pace::any_datagram_transport path = counted_path(std::move(socket));
            co_await path.send_to(pace::as_bytes("ping"), peer.local_endpoint());
            std::array<std::byte, 8> buffer{};
            const auto request = co_await peer.receive_from(buffer);
            CHECK(request.sender.port == local.port);
            co_await peer.send_to(pace::as_bytes("pong"), request.sender);
            const auto reply = co_await path.receive_from(buffer);
            CHECK(pace::as_string_view(std::span(buffer).first(reply.size)) == "pong");
            const auto* counted = path.target<counted_path>();
            REQUIRE(counted != nullptr);
            CHECK(counted->sent() == 1);
            CHECK(counted->received() == 1);
        }
    );
}

TEST_CASE("every kind of HTTP handler serves through a router")
{
    pace::run(
        []() -> pace::task<void>
        {
            const pace::http::handler routes = make_routes();
            CHECK((co_await routes({.method = "GET", .target = "/hello"})).body == "hello /hello");
            CHECK((co_await routes({.method = "GET", .target = "/later"})).body == "later\n");
            CHECK((co_await routes({.method = "POST", .target = "/upper", .body = "shout"})).body == "SHOUT");
            CHECK((co_await routes({.method = "GET", .target = "/health"})).body == "ok\n");
        }
    );
}

#ifdef PACE_HAS_QUIC
TEST_CASE("a QUIC policy set with every member replaced carries a stream")
{
    const auto certs = pace::test::certificates();
    pace::tls::config server;
    server.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    pace::tls::config client;
    client.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    pace::run(
        [&]() -> pace::task<void>
        {
            auto& io = pace::this_context();
            quic::basic_listener<custom_policies> listener(io, {"127.0.0.1", 0}, server);
            quic::basic_connection<custom_policies> connection(io, client);
            co_await connection.connect(listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes("ping"));
            stream.finish_write();
            auto accepted = co_await peer.accept_stream();
            std::array<std::byte, 4> received{};
            co_await pace::read_exact(accepted, received);
            CHECK(pace::as_string_view(received) == "ping");
            CHECK(connection.congestion().congestion_window() == 64 * 1200);
            CHECK(counted_socket::sent > 0);
            CHECK(datagram_counter::outgoing > 0);
            CHECK(datagram_counter::incoming > 0);
        }
    );
    CHECK(
        primary_first{}(
            std::array{quic::sched::path_candidate{.id = 3, .backup = true}, quic::sched::path_candidate{.id = 4}}
        )
        == 4
    );
    std::vector<std::byte> datagram{std::byte{1}, std::byte{2}};
    xor_mask mask;
    CHECK((mask.encode(datagram) && datagram != std::vector{std::byte{1}, std::byte{2}}));
    CHECK((mask.decode(datagram) && datagram == std::vector{std::byte{1}, std::byte{2}}));
    CHECK(server_tagged_ids{}().front() == std::byte{0x07});
    CHECK_FALSE(loopback_paths{}.accept({"127.0.0.1", 1}, {"192.0.2.1", 1}));
}
#endif

#ifdef PACE_HAS_PROXY
TEST_CASE("a custom SOCKS5 method, a whole policy and a coroutine authorization serve a CONNECT")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            auto origin = pace::tcp::listen(io, {"127.0.0.1", 0});
            counted_authentication policy{.inner = proxy::authentication(token_method{.token = "secret"})};
            const auto negotiations = policy.negotiations;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(proxy::serve(listener, loopback_only_options(), policy));
                    const proxy::address server{"127.0.0.1", listener.local_endpoint().port};
                    auto opened = co_await proxy::open(
                        server,
                        proxy::command::connect,
                        {"127.0.0.1", origin.local_endpoint().port},
                        proxy::authentication(token_method{.token = "secret"})
                    );
                    auto upstream = co_await origin.accept();
                    co_await pace::write(opened.transport, std::string("ping"));
                    std::array<std::byte, 4> received{};
                    co_await pace::read_exact(upstream, received);
                    CHECK(pace::as_string_view(received) == "ping");
                    bool rejected = false;
                    try
                    {
                        (void)co_await proxy::open(
                            server,
                            proxy::command::connect,
                            {"127.0.0.1", origin.local_endpoint().port},
                            proxy::authentication(token_method{.token = "wrong"})
                        );
                    }
                    catch (const std::system_error&)
                    {
                        rejected = true;
                    }
                    CHECK(rejected);
                    CHECK(*negotiations == 2);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_TLS
TEST_CASE("TLS runs over a custom byte stream with identity and verification callbacks")
{
    const auto certs = pace::test::certificates();
    const auto localhost = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    const auto leaf = localhost->chain().front();
    pace::run(
        [&]() -> pace::task<void>
        {
            auto [client_tcp, server_tcp] = co_await connected_pair();
            pace::tls::stream server(counted_stream(std::move(server_tcp)), server_config(localhost));
            pace::tls::stream client(
                counted_stream(std::move(client_tcp)),
                client_config(leaf),
                pace::tls::role::client
            );
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto accepted = group.spawn(server.handshake());
                    co_await client.handshake("localhost");
                    co_await std::move(accepted);
                }
            );
            co_await client.write_all(pace::as_bytes("ping"));
            std::array<std::byte, 4> received{};
            co_await pace::read_exact(server, received);
            CHECK(pace::as_string_view(received) == "ping");
        }
    );
}
#endif
