#include <pace/net.hpp>
#include <pace/runtime.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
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

struct not_a_stream
{
};

static_assert(pace::byte_stream<pace::any_stream>);
static_assert(pace::byte_stream<bare_stream>);
static_assert(std::is_convertible_v<pace::tcp::stream, pace::any_stream>);
static_assert(std::is_convertible_v<bare_stream, pace::any_stream>);
static_assert(!std::is_constructible_v<pace::any_stream, not_a_stream>);
static_assert(!std::is_constructible_v<pace::any_stream, pace::udp::socket>);
static_assert(!std::is_copy_constructible_v<pace::any_stream>);
static_assert(std::is_nothrow_move_constructible_v<pace::any_stream>);
static_assert(std::is_nothrow_move_assignable_v<pace::any_stream>);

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
            const std::string host = "relay.example";
            // A temporary peer: the any_datagram_transport task owns it while the wrapped send_to suspends.
            require(co_await path.send_to(pace::as_bytes("datagram"), named_peer{host, 1080}) == 8, "named send");
            std::array<std::byte, 32> buffer{};
            const auto received = co_await path.receive_from(buffer);
            require(
                pace::as_string_view(std::span(buffer).first(received.size)) == "datagram" && !received.truncated
                    && received.sender == named_peer{host, 1080},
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
