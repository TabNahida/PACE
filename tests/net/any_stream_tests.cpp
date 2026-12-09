#include <pace/net.hpp>
#include <pace/runtime.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
#endif
#ifdef PACE_HAS_QUIC
#include <pace/quic.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy.hpp>
#endif
#ifdef PACE_HAS_HTTP1
#include <pace/http/body.hpp>
#endif
#ifdef PACE_HAS_WEBSOCKET
#include <pace/websocket.hpp>
#endif
#ifdef PACE_HAS_WEBTRANSPORT
#include <pace/webtransport.hpp>
#endif
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace
{
using namespace std::chrono_literals;
using pace::test::require;

// A byte stream with only the members the concept requires: no is_open(), close_gracefully() or ALPN.
class bare_stream
{
public:
    explicit bare_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        return inner_.read_some(buffer);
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

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    [[nodiscard]] const pace::tcp::stream& socket() const noexcept
    {
        return inner_;
    }

private:
    pace::tcp::stream inner_;
};

// A byte stream that declares its reads and writes must not overlap.
class serial_stream : public bare_stream
{
public:
    using bare_stream::bare_stream;

    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return false;
    }

    [[nodiscard]] std::string selected_protocol() const
    {
        return "serial/1";
    }
};

// Ignores task cancellation, like a stream from a library that knows nothing of PACE's tokens: only close() ends
// its waits. Counts its shutdown_write() calls.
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
        ++*shutdowns_;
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

    [[nodiscard]] std::shared_ptr<int> shutdowns() const
    {
        return shutdowns_;
    }

private:
    pace::tcp::stream inner_;
    std::shared_ptr<int> shutdowns_ = std::make_shared<int>(0);
};

// A copyable byte stream: any_stream must take it only as an rvalue, never copy it silently.
class shared_stream
{
public:
    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        return inner_->read_some(buffer);
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner_->write_all(bytes);
    }

    pace::task<void> shutdown_write()
    {
        return inner_->shutdown_write();
    }

    void close() noexcept
    {
        inner_->close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_->context();
    }

private:
    std::shared_ptr<pace::tcp::stream> inner_;
};

struct not_a_stream
{
};

static_assert(pace::byte_stream<pace::any_stream>);
static_assert(pace::byte_stream<bare_stream>);
static_assert(std::is_convertible_v<pace::tcp::stream, pace::any_stream>);
static_assert(std::is_convertible_v<bare_stream, pace::any_stream>);
static_assert(std::is_copy_constructible_v<shared_stream> && pace::byte_stream<shared_stream>);
static_assert(std::is_convertible_v<shared_stream, pace::any_stream>);
static_assert(std::is_constructible_v<pace::any_stream, shared_stream&&>);
static_assert(!std::is_constructible_v<pace::any_stream, shared_stream&>);
static_assert(!std::is_constructible_v<pace::any_stream, const shared_stream&>);
static_assert(!std::is_constructible_v<pace::any_stream, const shared_stream&&>);
static_assert(!std::is_constructible_v<pace::any_stream, pace::tcp::stream&>);
static_assert(!std::is_constructible_v<pace::any_stream, not_a_stream>);
static_assert(!std::is_constructible_v<pace::any_stream, pace::udp::socket>);
static_assert(!std::is_copy_constructible_v<pace::any_stream>);
static_assert(std::is_nothrow_move_constructible_v<pace::any_stream>);
static_assert(std::is_nothrow_move_assignable_v<pace::any_stream>);

// Instantiates the model of every PACE byte stream, so their optional members pass the model's signature checks.
template <class Stream>
pace::any_stream wrap(Stream&& stream)
{
    return pace::any_stream(std::move(stream));
}

template pace::any_stream wrap(pace::tcp::stream&&);
template pace::any_stream wrap(bare_stream&&);
template pace::any_stream wrap(deaf_stream&&);
template pace::any_stream wrap(shared_stream&&);
#ifdef PACE_HAS_TLS
template pace::any_stream wrap(pace::tls::stream&&);
#endif
#ifdef PACE_HAS_QUIC
template pace::any_stream wrap(pace::quic::stream&&);
#endif
#ifdef PACE_HAS_PROXY
template pace::any_stream wrap(pace::proxy::stream&&);
#endif
#ifdef PACE_HAS_HTTP1
template pace::any_stream wrap(pace::http::tunnel&&);
#endif
#ifdef PACE_HAS_WEBSOCKET
template pace::any_stream wrap(pace::websocket::message_stream<pace::tcp::stream>&&);
#endif
#ifdef PACE_HAS_WEBTRANSPORT
template pace::any_stream wrap(pace::webtransport::stream&&);
#endif

struct connected_pair
{
    pace::tcp::stream client;
    pace::tcp::stream server;
};

pace::task<connected_pair> connect_pair(pace::io_context& io)
{
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
    auto server = co_await listener.accept();
    co_return connected_pair{std::move(client), std::move(server)};
}

template <class Stream>
pace::task<std::string> read_to_end(Stream& stream)
{
    std::string result;
    std::array<char, 4096> buffer{};
    while (const auto size = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        result.append(buffer.data(), size);
    }
    co_return result;
}

bool is_error(const std::system_error& error, std::errc code)
{
    return error.code() == code;
}

TEST_CASE("any_stream carries both directions of a TCP stream and reports what it wraps")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto [socket, server] = co_await connect_pair(io);
            pace::any_stream client(std::move(socket));
            require(client.is_open() && &client.context() == &io, "wrapped stream is open on its context");
            require(client.supports_concurrent_io() && client.selected_protocol().empty(), "TCP capabilities");
            require(client.target<pace::tcp::stream>() != nullptr, "target<tcp::stream>");
            require(client.target<bare_stream>() == nullptr, "target of another type");
            const auto& view = client;
            require(view.target<pace::tcp::stream>() == client.target<pace::tcp::stream>(), "const target");

            // One read and one write at once, as the wrapped tcp::stream allows.
            const std::string payload(256 * 1024, 'p');
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto echoed =
                        group.spawn([&]() -> pace::task<std::string> { co_return co_await read_to_end(client); });
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            const auto received = co_await read_to_end(server);
                            co_await pace::write(server, received);
                            co_await server.shutdown_write();
                        }
                    );
                    co_await pace::write(client, payload);
                    co_await client.shutdown_write();
                    require(co_await std::move(echoed) == payload, "echo through any_stream");
                    co_await group.join();
                }
            );
            client.close();
            require(!client.is_open(), "closed any_stream");
            client.close();
        }
    );
}

TEST_CASE("any_stream close cancels a suspended read and a moved-from stream is closed")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto [socket, server] = co_await connect_pair(io);
            pace::any_stream client(std::move(socket));
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto reader = group.spawn(
                        [&]() -> pace::task<bool>
                        {
                            std::array<std::byte, 16> buffer{};
                            try
                            {
                                (void)co_await client.read_some(buffer);
                            }
                            catch (const std::system_error& error)
                            {
                                co_return is_error(error, std::errc::operation_canceled);
                            }
                            co_return false;
                        }
                    );
                    co_await io.yield();
                    client.close();
                    require(co_await std::move(reader), "close() cancels a pending read");
                }
            );

            auto [second, peer] = co_await connect_pair(io);
            pace::any_stream original(std::move(second));
            pace::any_stream moved(std::move(original));
            require(moved.is_open(), "moved-to stream is open");
            // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is under test
            require(!original.is_open() && &original.context() == &io, "moved-from any_stream");
            original.close();
            bool rejected = false;
            try
            {
                std::array<std::byte, 1> buffer{};
                (void)co_await original.read_some(buffer);
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected, "a moved-from any_stream rejects reads");
            // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
            original = std::move(moved);
            co_await pace::write(original, std::string("x"));
            require(pace::as_string_view(co_await pace::read_exact(peer, 1)) == "x", "move-assigned stream works");
        }
    );
}

TEST_CASE("any_stream forwards optional members and falls back for streams without them")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto [socket, server] = co_await connect_pair(io);
            pace::any_stream serial = serial_stream(std::move(socket));
            require(!serial.supports_concurrent_io(), "supports_concurrent_io() forwarded");
            require(serial.selected_protocol() == "serial/1", "selected_protocol() forwarded");
            require(serial.target<serial_stream>() != nullptr, "target of the wrapped type");

            // No close_gracefully(): shutdown_write, drain until the peer's EOF, then close.
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::write(server, std::string("unread"));
                            require((co_await read_to_end(server)).empty(), "peer reads the shutdown");
                            server.close();
                        }
                    );
                    co_await serial.close_gracefully(5s);
                    require(!serial.is_open(), "close_gracefully closes");
                    co_await serial.close_gracefully();
                    co_await group.join();
                }
            );

            // The linger bounds the wait for a peer that never closes; reaching it is normal completion.
            auto [lingering, silent] = co_await connect_pair(io);
            pace::any_stream bounded = bare_stream(std::move(lingering));
            const auto started = std::chrono::steady_clock::now();
            co_await bounded.close_gracefully(50ms);
            require(!bounded.is_open(), "linger expiry closes");
            require(std::chrono::steady_clock::now() - started < 5s, "linger bounds the drain");
            require((co_await read_to_end(silent)).empty(), "the silent peer saw the FIN");

            // The caller's deadline still ends the drain, as an error.
            auto [waiting, quiet] = co_await connect_pair(io);
            pace::any_stream cancelled = bare_stream(std::move(waiting));
            bool timed_out = false;
            try
            {
                co_await pace::with_deadline(pace::deadline::after(30ms), cancelled.close_gracefully(10s));
            }
            catch (const std::system_error& error)
            {
                timed_out = is_error(error, std::errc::timed_out);
            }
            require(timed_out && !cancelled.is_open(), "a deadline ends close_gracefully and closes");

            auto [zero, peer] = co_await connect_pair(io);
            pace::any_stream immediate = bare_stream(std::move(zero));
            bool negative = false;
            try
            {
                co_await immediate.close_gracefully(-1ms);
            }
            catch (const std::invalid_argument&)
            {
                negative = true;
            }
            require(negative && immediate.is_open(), "negative linger throws before anything is sent");
            co_await immediate.close_gracefully(0ms);
            require(!immediate.is_open() && (co_await read_to_end(peer)).empty(), "zero linger");

            // A stream with close_gracefully() (tcp::stream) uses its own.
            auto [own, other] = co_await connect_pair(io);
            pace::any_stream graceful(std::move(own));
            co_await graceful.close_gracefully(0ms);
            require(!graceful.is_open() && (co_await read_to_end(other)).empty(), "forwarded close_gracefully");
        }
    );
}

TEST_CASE("any_stream ends the drain of a stream that ignores task cancellation and shuts it down once")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            // The caller's deadline closes a stream whose reads ignore the token.
            auto [waiting, quiet] = co_await connect_pair(io);
            pace::any_stream deaf = deaf_stream(std::move(waiting));
            const auto started = std::chrono::steady_clock::now();
            bool timed_out = false;
            try
            {
                co_await pace::with_deadline(pace::deadline::after(30ms), deaf.close_gracefully(10s));
            }
            catch (const std::system_error& error)
            {
                timed_out = is_error(error, std::errc::timed_out);
            }
            require(timed_out && !deaf.is_open(), "a deadline ends the drain of a deaf stream and closes it");
            require(std::chrono::steady_clock::now() - started < 5s, "the deaf drain ended promptly");

            // The linger also ends it without the caller's help.
            auto [lingering, silent] = co_await connect_pair(io);
            pace::any_stream bounded = deaf_stream(std::move(lingering));
            co_await bounded.close_gracefully(30ms);
            require(!bounded.is_open(), "the linger closes a deaf stream");

            // close_gracefully after the caller's own shutdown_write() does not shut down again.
            auto [half, peer] = co_await connect_pair(io);
            deaf_stream counted(std::move(half));
            const auto shutdowns = counted.shutdowns();
            pace::any_stream stream = std::move(counted);
            co_await stream.shutdown_write();
            require((co_await read_to_end(peer)).empty(), "peer read the FIN");
            peer.close();
            co_await stream.close_gracefully(5s);
            require(*shutdowns == 1 && !stream.is_open(), "one shutdown_write() in all");
        }
    );
}

TEST_CASE("an any_stream and a tunnel over it offer the TCP socket they wrap for splicing")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto [socket, peer] = co_await connect_pair(io);
            const auto fd = socket.native_handle();
            pace::any_stream wrapped(std::move(socket));
            auto* direct = pace::relay_access::forwarded_socket(wrapped, true);
            require(direct && direct->native_handle() == fd, "any_stream over tcp::stream offers its socket");
#if defined(__linux__)
            require(pace::relay_access::splice_socket(wrapped, true) == direct, "splice socket of an any_stream");
#endif
#ifdef PACE_HAS_HTTP1
            auto tunnel = pace::http::tunnel::own(std::move(wrapped));
            require(pace::relay_access::forwarded_socket(tunnel, false) == direct, "a tunnel over it does too");
#if defined(__linux__)
            require(pace::relay_access::splice_socket(tunnel, true) == direct, "splice socket through two layers");
#endif
            tunnel.close();
#endif
            // Application types cannot opt in, and the bare stream wrapped in an any_stream offers nothing.
            auto [other, other_peer] = co_await connect_pair(io);
            pace::any_stream opaque = bare_stream(std::move(other));
            require(pace::relay_access::forwarded_socket(opaque, true) == nullptr, "no socket for an application type");
        }
    );
}

TEST_CASE("pace::relay copies between two any_streams")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto [left_socket, left_peer] = co_await connect_pair(io);
            auto [right_socket, right_peer] = co_await connect_pair(io);
            pace::any_stream left(std::move(left_socket));
            pace::any_stream right(std::move(right_socket));
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto relayed = group.spawn(pace::relay(left, right, {.splice = true}));
                    co_await pace::write(left_peer, std::string("to the right"));
                    co_await left_peer.shutdown_write();
                    co_await pace::write(right_peer, std::string("to the left"));
                    co_await right_peer.shutdown_write();
                    require(co_await read_to_end(right_peer) == "to the right", "relay a to b");
                    require(co_await read_to_end(left_peer) == "to the left", "relay b to a");
                    const auto totals = co_await std::move(relayed);
                    require(totals.a_to_b == 12 && totals.b_to_a == 11, "relay totals");
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
std::filesystem::path certificate(const char* name)
{
    return pace::test::certificates() / name;
}

struct tls_configs
{
    pace::tls::config server;
    pace::tls::config client;
};

tls_configs make_tls_configs()
{
    tls_configs result;
    pace::tls::use_certificate_chain(result.server, certificate("localhost.pem"), certificate("localhost-key.pem"));
    result.server.alpn = {"x-test"};
    pace::tls::load_verify_file(result.client, certificate("ca.pem"));
    result.client.alpn = {"x-test"};
    return result;
}

TEST_CASE("any_stream wraps a TLS stream, and a TLS stream runs over an any_stream")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto configs = make_tls_configs();
            // TLS over any_stream over TCP: the generic tls::stream constructor takes it like any byte_stream.
            auto [socket, accepted] = co_await connect_pair(io);
            pace::tls::stream client(pace::any_stream(std::move(socket)), configs.client, pace::tls::role::client);
            pace::tls::stream server(std::move(accepted), configs.server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(server.handshake());
                    co_await client.handshake("localhost");
                    co_await group.join();
                }
            );
            // any_stream over that TLS stream: three layers, read and write at once.
            pace::any_stream outer(std::move(client));
            require(outer.selected_protocol() == "x-test", "ALPN through any_stream");
            require(outer.target<pace::tls::stream>() != nullptr, "target<tls::stream>");
            const std::string payload(64 * 1024, 's');
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto echoed =
                        group.spawn([&]() -> pace::task<std::string> { co_return co_await read_to_end(outer); });
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            const auto received = co_await read_to_end(server);
                            co_await pace::write(server, received);
                            co_await server.shutdown_write();
                        }
                    );
                    co_await pace::write(outer, payload);
                    co_await outer.shutdown_write();
                    require(co_await std::move(echoed) == payload, "TLS echo through any_stream layers");
                    co_await group.join();
                }
            );
            co_await outer.close_gracefully(0ms);
            require(!outer.is_open(), "TLS any_stream closed");
        }
    );
}

TEST_CASE("a cancelled TLS read over an any_stream leaves the stream usable")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto configs = make_tls_configs();
            auto [socket, accepted] = co_await connect_pair(io);
            pace::tls::stream client(pace::any_stream(std::move(socket)), configs.client, pace::tls::role::client);
            pace::tls::stream server(std::move(accepted), configs.server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(server.handshake());
                    co_await client.handshake("localhost");
                    co_await group.join();
                }
            );
            // A read parked on transport input and then cancelled: the tcp::stream inside reads interruptibly.
            pace::cancellation_source stop;
            const auto timer = io.call_after(20ms, [&stop] { stop.request_cancellation(); });
            std::array<std::byte, 16> buffer{};
            bool cancelled = false;
            try
            {
                (void)co_await pace::with_cancellation(stop.token(), client.read_some(buffer));
            }
            catch (const std::system_error& error)
            {
                cancelled = is_error(error, std::errc::operation_canceled);
            }
            require(cancelled && client.is_open(), "the cancelled read left the TLS stream open");
            co_await pace::write(server, std::string("after"));
            require(pace::as_string_view(co_await pace::read_exact(client, 5)) == "after", "the stream still reads");
        }
    );
}
#endif

#ifdef PACE_HAS_QUIC
pace::task<void> quic_sink(pace::quic::listener& listener, std::array<std::string, 2>& received, unsigned& done)
{
    auto connection = co_await listener.accept();
    for (auto& text : received)
    {
        auto stream = co_await connection.accept_stream();
        text = co_await read_to_end(stream);
        ++done;
    }
}

TEST_CASE("close_gracefully on an any_stream leaves a QUIC stream's FIN and data to be delivered")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tls::config server;
            pace::tls::config client;
            server.identity = pace::crypto::credentials::from_pem_files(
                certificate("localhost.pem").string(),
                certificate("localhost-key.pem").string()
            );
            client.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file(certificate("ca.pem").string());
            server.alpn = {"x-test"};
            client.alpn = {"x-test"};
            pace::quic::listener listener(io, {"127.0.0.1", 0}, server);
            std::array<std::string, 2> received;
            unsigned done = 0;
            io.spawn(quic_sink(listener, received, done));
            pace::quic::connection connection(io, client);
            co_await connection.connect(listener.local_endpoint(), "localhost");
            const std::string payload(256 * 1024, 'q');
            // Zero linger, then a linger the peer never answers (it does not finish its side): neither may reset.
            for (const auto linger : {0ms, 50ms})
            {
                auto opened = co_await connection.open_stream();
                pace::any_stream stream(std::move(opened));
                co_await stream.write_all(pace::as_bytes(payload));
                co_await stream.close_gracefully(linger);
                require(!stream.is_open(), "close_gracefully ends the any_stream");
            }
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (done < 2 && std::chrono::steady_clock::now() < deadline)
            {
                co_await pace::sleep_for(10ms);
            }
            require(done == 2 && received[0] == payload && received[1] == payload, "QUIC data and FIN delivered");
        }
    );
}
#endif

// A datagram path with peers named by host and port, like a SOCKS5 destination: here a loopback that answers each
// datagram from the peer it was sent to.
struct named_peer
{
    std::string host;
    std::uint16_t port = 0;
    bool operator==(const named_peer&) const = default;
};

class loopback_path
{
public:
    explicit loopback_path(pace::io_context& io)
        : io_(&io)
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, const named_peer& peer)
    {
        co_await io_->yield();
        // The peer is read after a suspension: any_datagram_transport must keep it alive.
        last_ = std::string(pace::as_string_view(bytes));
        from_ = peer;
        co_return bytes.size();
    }

    pace::task<pace::received_datagram<named_peer>> receive_from(std::span<std::byte> buffer)
    {
        if (closed_)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        co_await io_->yield();
        const auto size = std::min(buffer.size(), last_.size());
        std::copy_n(pace::as_bytes(last_).begin(), size, buffer.begin());
        co_return pace::received_datagram<named_peer>{size, from_, size < last_.size()};
    }

    void close() noexcept
    {
        closed_ = true;
    }

    pace::io_context& context() const noexcept
    {
        return *io_;
    }

private:
    pace::io_context* io_;
    std::string last_;
    named_peer from_;
    bool closed_ = false;
};

static_assert(pace::datagram_transport<pace::udp::socket, pace::udp::endpoint>);
static_assert(pace::datagram_transport<loopback_path, named_peer>);
static_assert(!pace::datagram_transport<loopback_path, pace::udp::endpoint>);
static_assert(!pace::datagram_transport<pace::tcp::stream, pace::udp::endpoint>);
static_assert(pace::datagram_transport<pace::any_datagram_transport<pace::udp::endpoint>, pace::udp::endpoint>);
static_assert(pace::datagram_transport<pace::any_datagram_transport<named_peer>, named_peer>);
static_assert(!std::is_constructible_v<pace::any_datagram_transport<named_peer>, pace::udp::socket>);
static_assert(!std::is_copy_constructible_v<pace::any_datagram_transport<named_peer>>);
static_assert(std::is_nothrow_move_constructible_v<pace::any_datagram_transport<named_peer>>);
static_assert(std::is_nothrow_move_assignable_v<pace::any_datagram_transport<named_peer>>);
static_assert(std::is_copy_constructible_v<loopback_path>);
static_assert(std::is_constructible_v<pace::any_datagram_transport<named_peer>, loopback_path&&>);
static_assert(!std::is_constructible_v<pace::any_datagram_transport<named_peer>, loopback_path&>);
static_assert(!std::is_constructible_v<pace::any_datagram_transport<named_peer>, const loopback_path&>);
static_assert(std::is_same_v<
              decltype(pace::any_datagram_transport(std::declval<pace::udp::socket>())),
              pace::any_datagram_transport<pace::udp::endpoint>>);

TEST_CASE("any_datagram_transport carries UDP datagrams and reports their sender and truncation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
            pace::any_datagram_transport path = pace::udp::bind(io, {"127.0.0.1", 0});
            require(path.is_open() && &path.context() == &io, "wrapped socket is open on its context");
            auto* socket = path.target<pace::udp::socket>();
            require(socket != nullptr && path.target<loopback_path>() == nullptr, "target<udp::socket>");
            const auto local = socket->local_endpoint();

            require(co_await path.send_to(pace::as_bytes("ping"), receiver.local_endpoint()) == 4, "send size");
            std::array<std::byte, 16> buffer{};
            const auto request = co_await receiver.receive_from(buffer);
            require(pace::as_string_view(std::span(buffer).first(request.size)) == "ping", "datagram sent");
            require(request.sender.port == local.port, "sender of the sent datagram");

            co_await receiver.send_to(pace::as_bytes("pong-pong"), local);
            std::array<std::byte, 4> small{};
            const auto reply = co_await path.receive_from(small);
            require(reply.size == 4 && reply.truncated, "truncated reply");
            require(reply.sender.port == receiver.local_endpoint().port, "reply sender");

            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto pending = group.spawn(
                        [&]() -> pace::task<bool>
                        {
                            try
                            {
                                (void)co_await path.receive_from(buffer);
                            }
                            catch (const std::system_error& error)
                            {
                                co_return is_error(error, std::errc::operation_canceled);
                            }
                            co_return false;
                        }
                    );
                    co_await io.yield();
                    path.close();
                    require(co_await std::move(pending), "close() cancels a pending receive");
                }
            );
            require(!path.is_open(), "closed path");

            auto moved = std::move(path);
            // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the moved-from state is under test
            require(!path.is_open() && &path.context() == &io, "moved-from path");
            bool rejected = false;
            try
            {
                // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
                (void)co_await path.send_to(pace::as_bytes("x"), receiver.local_endpoint());
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected, "a moved-from path rejects sends");
        }
    );
}

TEST_CASE("any_datagram_transport holds an application path with its own peer type")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::any_datagram_transport<named_peer> path = loopback_path(io);
            const named_peer relay{"relay.example", 1080};
            // A copy of the peer: the any_datagram_transport task owns it while the wrapped send_to suspends.
            require(co_await path.send_to(pace::as_bytes("datagram"), relay) == 8, "named send");
            std::array<std::byte, 32> buffer{};
            const auto received = co_await path.receive_from(buffer);
            require(
                pace::as_string_view(std::span(buffer).first(received.size)) == "datagram" && !received.truncated
                    && received.sender == relay,
                "named peer round trip"
            );
            path.close();
            bool cancelled = false;
            try
            {
                (void)co_await path.receive_from(buffer);
            }
            catch (const std::system_error& error)
            {
                cancelled = is_error(error, std::errc::operation_canceled);
            }
            require(cancelled && !path.is_open(), "closed application path");
        }
    );
}
} // namespace
