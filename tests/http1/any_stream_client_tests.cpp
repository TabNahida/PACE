// HTTP/1 client exchanges over a caller-provided byte stream: http1::basic_connection<pace::any_stream>.
#include <pace/http1.hpp>
#include <pace/runtime.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
#endif
#include "support/pace_test.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace
{
using namespace std::chrono_literals;
using pace::test::require;

// A stream from "another layer": it forwards to a TCP stream and counts what it carries, and has none of the
// optional members (is_open, close_gracefully, ALPN), like an application's tunnel type.
class layered_stream
{
public:
    explicit layered_stream(pace::tcp::stream inner, bool concurrent = true)
        : inner_(std::move(inner))
        , counters_(std::make_shared<counters>())
        , concurrent_(concurrent)
    {
    }

    struct counters
    {
        std::size_t sent = 0;
        std::size_t received = 0;
        std::size_t overlaps = 0;
        bool reading = false;
        bool writing = false;
    };

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        auto state = counters_;
        state->overlaps += state->writing ? 1 : 0;
        state->reading = true;
        const auto count = co_await inner_.read_some(buffer);
        state->reading = false;
        state->received += count;
        co_return count;
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        auto state = counters_;
        state->overlaps += state->reading ? 1 : 0;
        state->writing = true;
        co_await inner_.write_all(bytes);
        state->writing = false;
        state->sent += bytes.size();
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

    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return concurrent_;
    }

    [[nodiscard]] std::shared_ptr<counters> statistics() const
    {
        return counters_;
    }

private:
    pace::tcp::stream inner_;
    std::shared_ptr<counters> counters_;
    bool concurrent_;
};

static_assert(pace::byte_stream<layered_stream>);

// Ignores task cancellation, like a stream from a library that knows nothing of PACE's tokens: only close() ends
// its waits.
class deaf_stream
{
public:
    explicit deaf_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        return pace::shield(inner_.read_some(buffer));
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        return pace::shield(inner_.write_all(bytes));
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

private:
    pace::tcp::stream inner_;
};

pace::http::request message(std::string method, std::string target, std::string body = {})
{
    pace::http::request value;
    value.method = std::move(method);
    value.target = std::move(target);
    value.headers.push_back({"Host", "localhost"});
    value.body = std::move(body);
    return value;
}

pace::task<pace::http::response> route(pace::http::request value)
{
    if (value.target == "/chunked")
    {
        pace::http::response result{.body = "chunked body"};
        result.chunked = true;
        co_return result;
    }
    if (value.target == "/close")
    {
        co_return pace::http::response{.body = "last", .close = true};
    }
    co_return pace::http::response{.body = value.method + " " + value.target + " " + value.body};
}

pace::task<void> serve_plain(std::shared_ptr<pace::tcp::listener> listener)
{
    co_await pace::http1::serve(*listener, route);
}

// Answers one request with bytes that are not HTTP.
pace::task<void> serve_garbage(std::shared_ptr<pace::tcp::listener> listener)
{
    auto peer = co_await listener->accept();
    std::array<std::byte, 1024> buffer{};
    (void)co_await peer.read_some(buffer);
    co_await pace::write(peer, std::string("NOT HTTP\r\n\r\n"));
    (void)co_await peer.read_some(buffer);
}

// Reads the start of one request, answers 413 at once and then neither reads nor closes until cancelled.
pace::task<void> refuse_early(std::shared_ptr<pace::tcp::listener> listener)
{
    auto peer = co_await listener->accept();
    std::array<std::byte, 1024> buffer{};
    (void)co_await peer.read_some(buffer);
    co_await pace::write(peer, std::string("HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\n\r\n"));
    co_await pace::sleep_for(60s);
}

// Reads one request and never answers.
pace::task<void> answer_never(std::shared_ptr<pace::tcp::listener> listener)
{
    auto peer = co_await listener->accept();
    std::array<std::byte, 1024> buffer{};
    (void)co_await peer.read_some(buffer);
    co_await pace::sleep_for(60s);
}

pace::task<layered_stream> dial(const pace::tcp::listener& listener, bool concurrent = true)
{
    co_return layered_stream(co_await pace::tcp::connect(listener.local_endpoint()), concurrent);
}

pace::http::request websocket_offer()
{
    auto req = message("GET", "/chat");
    req.headers.push_back({"Upgrade", "websocket"});
    req.headers.push_back({"Origin", "https://example.org"});
    req.headers.push_back({"Cookie", "theme=dark"});
    req.headers.push_back({"Authorization", "Bearer example"});
    req.headers.push_back({"Sec-WebSocket-Version", "13"});
    req.headers.push_back({"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="});
    req.headers.push_back({"Sec-WebSocket-Protocol", "chat, test"});
    return req;
}

constexpr std::string_view switching =
    "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
    "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n";

TEST_CASE("HTTP/1 Upgrade validates the selection and hands off read-ahead over any_stream")
{
    CHECK(pace::http1::valid_websocket_key("dGhlIHNhbXBsZSBub25jZQ=="));
    CHECK_FALSE(pace::http1::valid_websocket_key("short"));
    CHECK(pace::http1::websocket_accept("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    CHECK(pace::http1::valid_websocket_protocol("chat, test", "test"));
    CHECK_FALSE(pace::http1::valid_websocket_protocol("chat, test", "Test"));
    CHECK_FALSE(pace::http1::valid_websocket_protocol("chat, ", "chat"));
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::http1::basic_connection<pace::any_stream> client(co_await dial(listener));
            auto peer = co_await listener.accept();
            const auto bytes = std::string(switching) + "Sec-WebSocket-Protocol: chat\r\n\r\nfirst";
            co_await pace::write(peer, bytes);
            auto opening = client.request_upgrade(websocket_offer());
            auto result = co_await pace::with_deadline(pace::deadline::after(2s), std::move(opening));
            require(result.tunnel && result.response.status == 101 && !client.is_open(), "switched connection retired");
            client.close();
            auto& tunnel = result.tunnel.value();
            require(pace::as_string_view(co_await pace::read_exact(tunnel, 5)) == "first", "read-ahead preserved");
            std::string wire;
            while (!wire.ends_with("\r\n\r\n"))
            {
                std::array<std::byte, 512> chunk{};
                const auto n = co_await peer.read_some(chunk);
                require(n && wire.size() < 2048, "expected an Upgrade request");
                wire.append(pace::as_string_view(std::span(chunk).first(n)));
            }
            require(
                wire.find("Connection: Upgrade") != std::string::npos
                    && wire.find("Cookie: theme=dark") != std::string::npos
                    && wire.find("Authorization: Bearer example") != std::string::npos
                    && wire.find("Origin: https://example.org") != std::string::npos
                    && wire.find("Sec-WebSocket-Protocol: chat, test") != std::string::npos,
                "end-to-end fields preserved"
            );
            co_await tunnel.write_all(pace::as_bytes("pong"));
            require(pace::as_string_view(co_await peer.read_exact(4)) == "pong", "tunnel write");
            tunnel.close();
        }
    );
}

TEST_CASE("HTTP/1 Upgrade keeps normal refusals and closes invalid switches")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::http1::basic_connection<pace::any_stream> client(co_await dial(listener));
            auto peer = co_await listener.accept();
            co_await pace::write(peer, "HTTP/1.1 403 Denied\r\nContent-Length: 2\r\n\r\nno");
            auto refusal = co_await client.request_upgrade(websocket_offer());
            require(
                !refusal.tunnel && refusal.response.status == 403 && refusal.response.body == "no" && client.is_open(),
                "ordinary response and reuse"
            );
            const std::array invalid{
                std::string(switching) + "Sec-WebSocket-Protocol: CHAT\r\n\r\n",
                std::string(switching) + "Sec-WebSocket-Accept: duplicate\r\n\r\n",
                std::string(
                    "HTTP/1.1 101 Switching\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Accept: "
                    "wrong\r\n\r\n"
                ),
                std::string("HTTP/1.1 101 Switching\r\nUpgrade: websocket\r\n\r\n"),
                std::string("HTTP/1.1 101 Switching\r\nConnection: Upgrade\r\nUpgrade: other\r\n\r\n")
            };
            for (const auto& reply : invalid)
            {
                pace::http1::basic_connection<pace::any_stream> bad(co_await dial(listener));
                auto remote = co_await listener.accept();
                co_await pace::write(remote, reply);
                try
                {
                    (void)co_await bad.request_upgrade(websocket_offer());
                    throw std::runtime_error("invalid switch accepted");
                }
                catch (const pace::http::protocol_error&)
                {
                }
                require(!bad.is_open(), "invalid switch left in pool");
            }
        }
    );
}

TEST_CASE("HTTP/1 Upgrade timeout closes even a transport ignoring cancellation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto peer = co_await listener.accept();
            pace::http1::basic_connection<pace::any_stream> client(deaf_stream(std::move(socket)));
            bool expired = false;
            auto opening = client.request_upgrade(websocket_offer());
            try
            {
                (void)co_await pace::with_deadline(pace::deadline::after(50ms), std::move(opening));
            }
            catch (const std::system_error& error)
            {
                expired = error.code() == std::errc::timed_out;
            }
            require(expired && !client.is_open(), "upgrade timeout");
        }
    );
}

TEST_CASE("an HTTP/1 connection runs over any byte stream wrapped in any_stream")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_plain(listener));

            auto layer = co_await dial(*listener);
            const auto statistics = layer.statistics();
            pace::http1::basic_connection<pace::any_stream> client(std::move(layer));
            require(client.transport().target<layered_stream>() != nullptr, "the connection owns the layered stream");

            const auto first = co_await client.request(message("GET", "/a"));
            require(first.status == 200 && first.body == "GET /a " && client.is_open(), "GET over any_stream");
            const auto chunked = co_await client.request(message("GET", "/chunked"));
            require(chunked.body == "chunked body" && chunked.chunked && client.is_open(), "chunked response, reused");
            // A body is uploaded while the response is read, as over TCP.
            const std::string upload(256 * 1024, 'u');
            const auto posted = co_await client.request(message("POST", "/upload", upload));
            require(posted.body == "POST /upload " + upload && client.is_open(), "POST body over any_stream");
            require(statistics->sent > upload.size() && statistics->received > upload.size(), "bytes went through");

            const auto last = co_await client.request(message("GET", "/close"));
            require(last.body == "last" && last.close && !client.is_open(), "Connection: close ends the connection");
            bool closed = false;
            try
            {
                (void)co_await client.request(message("GET", "/again"));
            }
            catch (const std::logic_error&)
            {
                closed = true;
            }
            require(closed, "a closed connection refuses requests");
        }
    );
}

TEST_CASE("an HTTP/1 connection over a stream without concurrent I/O sends the body before reading")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_plain(listener));
            auto layer = co_await dial(*listener, false);
            const auto statistics = layer.statistics();
            pace::http1::basic_connection<pace::any_stream> client(std::move(layer));
            const std::string upload(512 * 1024, 's');
            auto request = message("POST", "/serial", upload);
            const auto posted = co_await client.request(request);
            require(posted.body == "POST /serial " + upload && client.is_open(), "sequential POST");
            request.chunked = true;
            const auto chunked = co_await client.request(request);
            require(chunked.body == "POST /serial " + upload && client.is_open(), "sequential chunked POST");
            require(statistics->overlaps == 0, "no read overlapped a write");
        }
    );
}

TEST_CASE("an HTTP/1 connection over any_stream closes on a bad response and with the graceful policy")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_garbage(listener));
            auto layer = co_await dial(*listener);
            pace::http1::basic_connection<pace::any_stream> broken(std::move(layer));
            bool rejected = false;
            try
            {
                (void)co_await broken.request(message("GET", "/"));
            }
            catch (const pace::http::protocol_error&)
            {
                rejected = true;
            }
            require(rejected && !broken.is_open() && !broken.transport().is_open(), "bad response closes");

            // The graceful policy on a stream without close_gracefully(): FIN, then wait for the peer's close.
            auto listener_ptr = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_plain(listener_ptr));
            auto patient = co_await dial(*listener_ptr);
            pace::http1::basic_connection<pace::any_stream> graceful(
                std::move(patient),
                {},
                {.close_policy = pace::http1::client_close_policy::graceful, .close_linger = 2s}
            );
            auto last = message("GET", "/bye");
            last.keep_alive = false;
            const auto reply = co_await graceful.request(last);
            require(reply.body == "GET /bye " && reply.close && !graceful.transport().is_open(), "graceful close");
        }
    );
}

TEST_CASE("an HTTP/1 exchange ends on an early response or a deadline even if the stream ignores cancellation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            // The server answers 413 and stops reading: the blocked upload must not hold the response back.
            auto refusing = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(refuse_early(refusing));
            auto socket = co_await pace::tcp::connect(refusing->local_endpoint());
            pace::http1::basic_connection<pace::any_stream> uploading(deaf_stream(std::move(socket)));
            const std::string upload(64 * 1024 * 1024, 'x');
            auto post = message("POST", "/too-large", upload);
            const auto started = std::chrono::steady_clock::now();
            const auto refused = co_await uploading.request(std::move(post));
            require(refused.status == 413 && refused.close && !uploading.is_open(), "early 413 over a deaf stream");
            require(std::chrono::steady_clock::now() - started < 10s, "the early response returned promptly");

            // The server never answers: the caller's deadline ends the exchange and closes the stream.
            auto silent = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(answer_never(silent));
            auto quiet = co_await pace::tcp::connect(silent->local_endpoint());
            pace::http1::basic_connection<pace::any_stream> waiting(deaf_stream(std::move(quiet)));
            bool timed_out = false;
            auto get = message("GET", "/");
            auto exchange = waiting.request(std::move(get));
            try
            {
                (void)co_await pace::with_deadline(pace::deadline::after(100ms), std::move(exchange));
            }
            catch (const std::system_error& error)
            {
                timed_out = error.code() == std::errc::timed_out;
            }
            require(timed_out && !waiting.is_open(), "a deadline ends an exchange over a deaf stream");
        }
    );
}

// The tunnels the HTTP/1 server hands out offer their TCP socket to pace::relay's splice, borrowed or owned.
TEST_CASE("HTTP/1 server tunnels expose the socket under them for splicing")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            for (const auto ownership : {pace::http::tunnel_ownership::borrowed, pace::http::tunnel_ownership::owned})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                const auto fd = server.native_handle();
                co_await pace::write(
                    client,
                    std::string("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n")
                );
                bool borrowed_spliceable = false;
                std::optional<pace::http::tunnel> kept;
                pace::http::handler handle = [&](pace::http::request,
                                                 pace::http::body_reader&,
                                                 pace::http::body_writer& writer) -> pace::task<void>
                {
                    auto tunnel = co_await writer.accept_tunnel({.status = 200}, ownership);
                    if (ownership == pace::http::tunnel_ownership::borrowed)
                    {
                        auto* reading = pace::relay_access::forwarded_socket(tunnel, true);
                        auto* writing = pace::relay_access::forwarded_socket(tunnel, false);
                        borrowed_spliceable = reading && writing && reading->native_handle() == fd;
#if defined(__linux__)
                        borrowed_spliceable = borrowed_spliceable && pace::relay_access::splice_socket(tunnel, true);
#endif
                    }
                    else
                    {
                        kept.emplace(std::move(tunnel));
                    }
                };
                co_await pace::http1::serve_connection(std::move(server), std::move(handle));
                if (ownership == pace::http::tunnel_ownership::borrowed)
                {
                    require(borrowed_spliceable, "a borrowed CONNECT tunnel offers its socket");
                }
                else
                {
                    require(kept.has_value(), "the handler kept the owned tunnel");
                    auto* reading = pace::relay_access::forwarded_socket(*kept, true);
                    require(reading && reading->native_handle() == fd, "an owned CONNECT tunnel offers its socket");
#if defined(__linux__)
                    require(pace::relay_access::splice_socket(*kept, false) == reading, "owned tunnel splice socket");
#endif
                    kept->close();
                }
            }
        }
    );
}

#ifdef PACE_HAS_TLS
std::filesystem::path certificate(const char* name)
{
    return pace::test::certificates() / name;
}

pace::task<void> serve_secure(std::shared_ptr<pace::tcp::listener> listener, std::shared_ptr<pace::tls::config> tls)
{
    co_await pace::http1::serve(*listener, *tls, route);
}

std::shared_ptr<pace::tls::config> server_config(std::string protocol)
{
    auto configuration = std::make_shared<pace::tls::config>();
    pace::tls::use_certificate_chain(*configuration, certificate("localhost.pem"), certificate("localhost-key.pem"));
    configuration->alpn = {std::move(protocol)};
    return configuration;
}

pace::tls::config client_config(std::string protocol)
{
    pace::tls::config configuration;
    pace::tls::load_verify_file(configuration, certificate("ca.pem"));
    configuration.alpn = {std::move(protocol)};
    return configuration;
}

// TLS over the layered stream, so https runs over a stream that is neither TCP nor a PACE proxy stream.
pace::task<pace::tls::stream> secure_dial(
    const pace::tcp::listener& listener,
    const pace::tls::config& trust,
    bool concurrent = true
)
{
    auto layer = co_await dial(listener, concurrent);
    pace::tls::stream secure(std::move(layer), trust, pace::tls::role::client);
    co_await secure.handshake("localhost");
    co_return secure;
}

pace::task<void> secure_switch(std::shared_ptr<pace::tcp::listener> listener)
{
    auto cfg = server_config("http/1.1");
    pace::tls::stream peer(co_await listener->accept(), *cfg, pace::tls::role::server);
    co_await peer.handshake();
    std::array<std::byte, 1024> head{};
    (void)co_await peer.read_some(head);
    const auto reply = std::string(switching) + "\r\npayload";
    co_await peer.write_all(pace::as_bytes(reply));
}

TEST_CASE("HTTP/1 Upgrade takes ownership of TLS over an application stream")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(secure_switch(listener));
            const auto trust = client_config("http/1.1");
            pace::http1::basic_connection<pace::any_stream> client(co_await secure_dial(*listener, trust));
            auto reply = co_await client.request_upgrade(websocket_offer());
            require(reply.tunnel && !client.is_open(), "TLS tunnel handoff");
            require(
                pace::as_string_view(co_await pace::read_exact(reply.tunnel.value(), 7)) == "payload",
                "TLS read-ahead"
            );
        }
    );
}

TEST_CASE("https runs over a caller's stream by wrapping it in tls::stream, with or without any_stream on top")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_secure(listener, server_config("http/1.1")));
            const auto trust = client_config("http/1.1");

            // tls::stream over the layered stream: the existing secure_connection.
            auto first = co_await secure_dial(*listener, trust);
            pace::http1::secure_connection direct(std::move(first));
            require((co_await direct.request(message("GET", "/tls"))).body == "GET /tls ", "https over a layer");

            // any_stream over tls::stream over the layered stream over TCP.
            auto second = co_await secure_dial(*listener, trust);
            pace::http1::basic_connection<pace::any_stream> layered(std::move(second));
            require(layered.transport().selected_protocol() == "http/1.1", "ALPN visible through any_stream");
            const std::string upload(128 * 1024, 't');
            const auto posted = co_await layered.request(message("POST", "/tls", upload));
            require(posted.body == "POST /tls " + upload && layered.is_open(), "https POST through layers");
            const auto chunked = co_await layered.request(message("GET", "/chunked"));
            require(chunked.body == "chunked body" && layered.is_open(), "https keep-alive through layers");
            const auto last = co_await layered.request(message("GET", "/close"));
            require(last.close && !layered.is_open(), "https close through layers");

            // TLS over a transport that cannot overlap a read and a write: the body goes first, then the response.
            auto serial = co_await secure_dial(*listener, trust, false);
            pace::http1::secure_connection sequential(std::move(serial));
            const auto uploaded = co_await sequential.request(message("POST", "/serial", upload));
            require(
                uploaded.body == "POST /serial " + upload && sequential.is_open(),
                "https POST over a serial layer"
            );

            // ALPN other than http/1.1 is refused before a byte is sent, as with tls::stream.
            auto h2_listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(serve_secure(h2_listener, server_config("h2")));
            const auto h2_trust = client_config("h2");
            auto third = co_await secure_dial(*h2_listener, h2_trust);
            pace::http1::basic_connection<pace::any_stream> wrong(std::move(third));
            bool refused = false;
            try
            {
                (void)co_await wrong.request(message("GET", "/"));
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            require(refused, "an h2-negotiated any_stream is refused");
        }
    );
}
#endif
} // namespace
