#pragma once

// Drives one fuzz input through PACE's public API over a loopback TCP connection.
//
// Fuzz targets go through the same entry points applications use (for example
// http1::serve_connection), so they keep working when the parsers behind those entry points are
// rewritten. Protocol errors are expected outcomes and are swallowed; only crashes, sanitizer
// reports, hangs and leaks count as findings.

#include <pace/net/tcp.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

namespace pace::fuzz
{
// Upper bound on what a target sends or reads back, so one input stays fast.
inline constexpr std::size_t max_reply_bytes = 256 * 1024;

inline std::string_view as_string_view(const std::uint8_t* data, std::size_t size)
{
    return {reinterpret_cast<const char*>(data), size};
}

// Reads until EOF or until `limit` bytes, ignoring errors.
inline task<void> drain(tcp::stream& stream, std::size_t limit = max_reply_bytes)
{
    char buffer[4096];
    std::size_t total = 0;
    try
    {
        while (total < limit)
        {
            const auto read = co_await stream.read_some(pace::as_writable_bytes(std::span<char>(buffer)));
            if (read == 0)
            {
                break;
            }
            total += read;
        }
    }
    catch (const std::exception&)
    {
    }
}

// Hang diagnostics for libFuzzer runs: libFuzzer's timeout only prints the main thread, which sits in the
// reactor's wait. A watchdog thread reports which step of the current input has not finished after 5 s.
namespace watch
{
inline std::atomic<std::uint64_t> input{0};
inline std::atomic<const char*> client{"idle"};
inline std::atomic<const char*> server{"idle"};

inline void begin()
{
    static const bool started = []
    {
        std::thread(
            []
            {
                std::uint64_t seen = 0;
                unsigned stalled = 0;
                for (;;)
                {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    const auto now = input.load();
                    stalled = now == seen && client.load() != std::string_view("idle") ? stalled + 1 : 0;
                    seen = now;
                    if (stalled == 5)
                    {
                        std::fprintf(
                            stderr,
                            "fuzz harness stalled: client at %s, server at %s\n",
                            client.load(),
                            server.load()
                        );
                        std::fflush(stderr);
                    }
                }
            }
        ).detach();
        return true;
    }();
    (void)started;
    ++input;
    client = "start";
    server = "start";
}

inline void end()
{
    client = "idle";
}
} // namespace watch

// Keep one destination on Linux so the kernel selects client ports against the same
// endpoint each time. Rotating both address and port creates a new connection-tracking
// entry per input and can exhaust the runner's table while the server is still in accept.
inline tcp::listener loopback_listener(io_context& io)
{
#ifdef __linux__
    static thread_local tcp::endpoint endpoint{"127.0.0.1", 0};
    if (endpoint.port != 0)
    {
        try
        {
            return tcp::listener(io, endpoint);
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::address_in_use)
            {
                throw;
            }
            // Another process acquired the port between inputs. Reserve a new one.
        }
    }
    tcp::listener listener(io, {"127.0.0.1", 0});
    endpoint = listener.local_endpoint();
    return listener;
#else
    return tcp::listener(io, {"127.0.0.1", 0});
#endif
}

// The spawned server coroutines below take everything they use by value. pace::run returns once the
// entry coroutine finishes, but the reactor still resumes a server that is closing its connection, so a
// server must never refer to the entry coroutine's locals.

// How long a connect may take before the harness retries it. Loopback connects complete at once; one that
// does not met a stale four-tuple or a full connection-tracking table on the host, which is not a finding.
// Neither is a host out of ephemeral ports.
inline constexpr auto connect_patience = std::chrono::seconds(2);
inline constexpr int connect_attempts = 3;

// How long a server may run after the client has closed its side. A server that is still running then waits
// for input that can never arrive (a missing EOF or error check, a lost wake-up) and is reported as a hang.
inline constexpr auto server_patience = std::chrono::seconds(3);

// The harness side closes first, so it would leave every connection in TIME_WAIT, and at thousands of
// inputs per second the host runs out of ephemeral ports (macOS keeps 16384 of them for 30 s). A zero
// linger makes the final close() drop the connection instead: close_gracefully has already half-closed it
// and read the peer's EOF, so the peer sees an orderly end unless it is still sending.
inline void drop_on_close(native_socket_type socket)
{
    ::linger option{};
    option.l_onoff = 1;
    option.l_linger = 0;
#if defined(_WIN32)
    const auto handle = static_cast<SOCKET>(socket);
#else
    const auto handle = socket;
#endif
    ::setsockopt(handle, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&option), sizeof(option));
}

// Connects to the harness listener, retrying a connect that stalls or finds no free port. Returns no stream
// when every attempt fails that way.
inline task<std::optional<tcp::stream>> connect_loopback(io_context& io, tcp::endpoint endpoint)
{
    for (int attempt = 0; attempt < connect_attempts; ++attempt)
    {
        try
        {
            co_return co_await with_deadline(
                deadline::after(connect_patience),
                [&]() { return tcp::connect(endpoint, {.context = &io, .transport = {.pre_connect = drop_on_close}}); }
            );
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::timed_out && error.code() != std::errc::address_not_available)
            {
                throw;
            }
        }
        co_await io.sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, "fuzz harness: loopback connect failed %d times; skipping the input\n", connect_attempts);
    co_return std::nullopt;
}

// The input is what a client sends to a server-side handler: `serve(stream)` owns the accepted
// connection. The client writes the input, half-closes, and drains whatever the server answers. The server
// must then return within server_patience; otherwise the harness aborts, so libFuzzer saves the input.
template <class Serve>
void feed_server(std::string_view input, Serve serve)
{
    watch::begin();
    const auto finished = std::make_shared<bool>(false);
    pace::run(
        [&](io_context& io) -> task<void>
        {
            auto listener = loopback_listener(io);
            const auto endpoint = listener.local_endpoint();
            auto server = [](tcp::listener listener, Serve serve, std::shared_ptr<bool> finished) -> task<void>
            {
                try
                {
                    watch::server = "accept";
                    auto stream = co_await listener.accept();
                    watch::server = "serve";
                    co_await serve(std::move(stream));
                    watch::server = "returned";
                }
                catch (const std::exception&)
                {
                    watch::server = "threw";
                }
                *finished = true;
            };
            io.spawn(server(std::move(listener), serve, finished));
            watch::client = "connect";
            auto client = co_await connect_loopback(io, endpoint);
            if (!client)
            {
                co_return;
            }
            try
            {
                watch::client = "write";
                co_await client->write_all(pace::as_bytes(input));
                watch::client = "close_gracefully";
                co_await client->close_gracefully(std::chrono::milliseconds(200), max_reply_bytes);
            }
            catch (const std::exception&)
            {
                client->close();
            }
            watch::client = "await server";
            const auto patience = deadline::after(server_patience);
            while (!*finished && !patience.expired())
            {
                co_await io.sleep_for(std::chrono::milliseconds(1));
            }
            if (!*finished)
            {
                std::fprintf(
                    stderr,
                    "fuzz harness: the server is still at %s %lld s after the client closed\n",
                    watch::server.load(),
                    static_cast<long long>(server_patience.count())
                );
                std::fflush(stderr);
                std::abort();
            }
            watch::client = "entry returned";
        }
    );
    watch::end();
}

// The answer of feed_client's fake server: the input as it is.
struct verbatim
{
    std::string operator()(std::string_view /*request*/, std::string_view input) const
    {
        return std::string(input);
    }
};

// The input is what a server answers: `talk(endpoint)` is client code that connects to the
// returned endpoint. The fake server reads the request headers, writes `answer(request, input)` and closes.
template <class Talk, class Answer = verbatim>
void feed_client(std::string_view input, Talk talk, Answer answer = {})
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            auto listener = loopback_listener(io);
            const auto endpoint = listener.local_endpoint();
            auto server = [](tcp::listener listener, std::string input, Answer answer) -> task<void>
            {
                try
                {
                    auto peer = co_await listener.accept();
                    drop_on_close(peer.native_handle());
                    std::string request;
                    char buffer[4096];
                    while (request.find("\r\n\r\n") == std::string::npos && request.size() < 64 * 1024)
                    {
                        const auto read = co_await peer.read_some(pace::as_writable_bytes(std::span<char>(buffer)));
                        if (read == 0)
                        {
                            break;
                        }
                        request.append(buffer, read);
                    }
                    const auto reply = answer(request, input);
                    co_await peer.write_all(pace::as_bytes(reply));
                    co_await peer.close_gracefully(std::chrono::milliseconds(200), max_reply_bytes);
                }
                catch (const std::exception&)
                {
                }
            };
            io.spawn(server(std::move(listener), std::string(input), answer));
            try
            {
                co_await talk(io, endpoint);
            }
            catch (const std::exception&)
            {
            }
        }
    );
}
} // namespace pace::fuzz
