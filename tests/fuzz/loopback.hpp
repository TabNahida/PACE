#pragma once

// Drives one fuzz input through PACE's public API over a loopback TCP connection.
//
// Fuzz targets go through the same entry points applications use (for example
// http1::serve_connection), so they keep working when the parsers behind those entry points are
// rewritten. Protocol errors are expected outcomes and are swallowed; only crashes, sanitizer
// reports, hangs and leaks count as findings.

#include <pace/net/tcp.hpp>
#include <pace/runtime/run.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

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

// The input is what a client sends to a server-side handler: `serve(stream)` owns the accepted
// connection. The client writes the input, half-closes, and drains whatever the server answers.
template <class Serve>
void feed_server(std::string_view input, Serve serve)
{
    watch::begin();
    pace::run(
        [&](io_context& io) -> task<void>
        {
            auto listener = loopback_listener(io);
            const auto endpoint = listener.local_endpoint();
            auto server = [](tcp::listener listener, Serve serve) -> task<void>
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
            };
            io.spawn(server(std::move(listener), serve));
            watch::client = "connect";
            auto client = co_await tcp::connect(endpoint, {.context = &io});
            try
            {
                watch::client = "write";
                co_await client.write_all(pace::as_bytes(input));
                watch::client = "close_gracefully";
                co_await client.close_gracefully(std::chrono::milliseconds(200), max_reply_bytes);
                watch::client = "entry returned";
            }
            catch (const std::exception&)
            {
                watch::client = "entry threw";
            }
        }
    );
    watch::end();
}

// The input is what a server answers: `talk(endpoint)` is client code that connects to the
// returned endpoint. The fake server reads the request headers, writes the input and closes.
template <class Talk>
void feed_client(std::string_view input, Talk talk)
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            auto listener = loopback_listener(io);
            const auto endpoint = listener.local_endpoint();
            auto server = [](tcp::listener listener, std::string answer) -> task<void>
            {
                try
                {
                    auto peer = co_await listener.accept();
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
                    co_await peer.write_all(pace::as_bytes(answer));
                    co_await peer.close_gracefully(std::chrono::milliseconds(200), max_reply_bytes);
                }
                catch (const std::exception&)
                {
                }
            };
            io.spawn(server(std::move(listener), std::string(input)));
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
