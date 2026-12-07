#include <pace/http1.hpp>
#include <pace/http2.hpp>
#include <pace/http3.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/runtime.hpp>
#ifdef PACE_HAS_WEBSOCKET
#include <pace/websocket.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <map>
#include <thread>

namespace
{
using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

pace::task<pace::http::response> respond(pace::http::request request)
{
    const auto& path = request.target;
    if (path == "/64.bin" || path == "/4096.bin")
    {
        co_return pace::http::response{
            .body = std::string(path == "/64.bin" ? 64 : 4096, 'x'),
            .content_type = "application/octet-stream"
        };
    }
    co_return pace::http::response{.status = 404, .body = {}};
}

pace::task<void> tls_exchange(pace::tcp::stream socket, const pace::tls::config& settings)
{
    try
    {
        auto stream = co_await pace::tls::accept(std::move(socket), settings);
        std::array<std::byte, 1> end{};
        if (co_await stream.read_some(end))
        {
            throw std::runtime_error("unexpected data after TLS request");
        }
        co_await stream.close_gracefully();
    }
    catch (const std::exception& error)
    {
        std::cerr << "TLS peer: " << error.what() << '\n';
    }
}

pace::task<void> tls_server(pace::tcp::listener& listener, const pace::tls::config& settings)
{
    while (true)
    {
        auto socket = co_await listener.accept();
        socket.set_no_delay();
        listener.context().spawn(tls_exchange(std::move(socket), settings));
    }
}

// The SecNetPerf protocol starts each request with the response length as a network-order uint64.
pace::task<void> perf_stream(pace::quic::stream stream)
{
    try
    {
        std::array<std::byte, 8> size{};
        co_await pace::read_exact(stream, size);
        std::uint64_t remaining = 0;
        for (auto byte : size)
        {
            remaining = (remaining << 8) | std::to_integer<unsigned>(byte);
        }
        static constexpr std::array<std::byte, 65536> payload{};
        std::array<std::byte, 1024> rest{};
        while (co_await stream.read_some(rest))
        {
        }
        if (remaining > 67108864)
        {
            throw std::runtime_error("response exceeds benchmark limit");
        }
        while (remaining)
        {
            const auto count = std::min<std::uint64_t>(remaining, payload.size());
            co_await stream.write_all(std::span(payload).first(count));
            remaining -= count;
        }
        stream.finish_write();
        co_await stream.drain();
    }
    catch (const std::exception& error)
    {
        std::cerr << "QUIC stream: " << error.what() << '\n';
    }
}

pace::task<void> perf_connection(pace::quic::connection connection)
{
    try
    {
        while (true)
        {
            auto stream = co_await connection.accept_stream();
            stream.context().spawn(perf_stream(std::move(stream)));
        }
    }
    catch (const std::system_error&)
    {
        // Closing the client ends this connection's accept loop.
    }
}

pace::task<void> perf_server(pace::quic::listener& listener)
{
    while (true)
    {
        auto connection = co_await listener.accept();
        listener.context().spawn(perf_connection(std::move(connection)));
    }
}

#ifdef PACE_HAS_WEBSOCKET
pace::task<void> websocket_echo(pace::tcp::stream socket)
{
    socket.set_no_delay();
    pace::websocket::stream stream(std::move(socket), pace::websocket::role::server);
    (void)co_await stream.accept();
    while (auto message = co_await stream.receive())
    {
        co_await stream.send(std::move(*message));
    }
}

pace::task<void> websocket_server(pace::tcp::listener& listener)
{
    for (;;)
    {
        listener.context().spawn(websocket_echo(co_await listener.accept()));
    }
}
#endif

void serve(int argc, char** argv)
{
    const std::string_view mode(argv[1]);
    const auto port = static_cast<std::uint16_t>(std::stoul(argv[2]));
    const auto workers = std::stoul(argv[3]);
    pace::tls::config settings;
    settings.version = pace::tls::protocol_version::tls13;
    settings.groups = {pace::crypto::named_group::x25519};
    settings.tls13_ciphers = {pace::crypto::cipher::aes_128_gcm};
    if (argc >= 6)
    {
        pace::tls::use_certificate_chain(settings, argv[4], argv[5]);
    }
    if (mode == "tls")
    {
        if (std::string_view(argv[6]) == "12")
        {
            settings.version = pace::tls::protocol_version::tls12;
        }
        if (std::string_view(argv[7]) == "P-256")
        {
            settings.groups = {pace::crypto::named_group::p256};
        }
        if (std::string_view(argv[8]) == "resumed")
        {
            settings.tickets = std::make_shared<pace::tls::ticket_keys>();
        }
    }
    if (mode == "h3" || mode == "quic")
    {
        settings.alpn = {mode == "h3" ? "h3" : "perf"};
        pace::io_context io;
        auto listener = pace::quic::listen(io, {"127.0.0.1", port}, settings);
        pace::http3::limits limits;
        limits.max_requests_per_connection = 10'000'000;
        if (mode == "h3")
        {
            io.spawn(pace::http3::serve(listener, respond, {.bounds = limits}));
        }
        else
        {
            io.spawn(perf_server(listener));
        }
        std::cout << "ready " << pace::to_string(io.backend()) << std::endl;
        io.run();
        return;
    }

    if (mode == "h2-tls")
    {
        settings.alpn = {"h2"};
    }
    pace::runtime pool(workers);
    std::vector<pace::tcp::listener> listeners;
    listeners.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i)
    {
        auto& io = pool.context(i);
        auto& listener = listeners.emplace_back(
            io,
            pace::tcp::endpoint{"127.0.0.1", port},
            pace::tcp::listen_options{.reuse_port = workers > 1}
        );
#ifdef PACE_HAS_WEBSOCKET
        if (mode == "ws")
        {
            io.spawn(websocket_server(listener));
            continue;
        }
#endif
        if (mode == "tls")
        {
            io.spawn(tls_server(listener, settings));
        }
        else if (mode == "h1" || mode == "h1-tls")
        {
            pace::http1::limits limits;
            limits.max_requests_per_connection = 10'000'000;
            if (mode == "h1")
            {
                io.spawn(pace::http1::serve(listener, respond, {.bounds = limits}));
            }
            else
            {
                io.spawn(pace::http1::serve(listener, settings, respond, {.bounds = limits}));
            }
        }
        else
        {
            pace::http2::limits limits;
            limits.max_requests_per_connection = 10'000'000;
            if (mode == "h2")
            {
                io.spawn(pace::http2::serve(listener, respond, {.bounds = limits}));
            }
            else if (mode == "h2-tls")
            {
                io.spawn(pace::http2::serve(listener, settings, respond, {.bounds = limits}));
            }
            else
            {
                throw std::invalid_argument("unknown server mode");
            }
        }
    }
    std::cout << "ready " << pace::to_string(pool.context(0).backend()) << std::endl;
    pool.run_on_current_thread();
}

using histogram = std::map<long long, std::uint64_t>;

pace::task<void> h3_stream(
    pace::http3::connection& connection,
    const std::string& path,
    std::size_t size,
    clock_type::time_point end,
    histogram& latencies
)
{
    while (clock_type::now() < end)
    {
        pace::http::request request;
        request.method = "GET";
        request.target = path;
        const auto start = clock_type::now();
        const auto reply = co_await connection.request(std::move(request));
        const auto finished = clock_type::now();
        if (reply.status != 200 || reply.body.size() != size || reply.body.find_first_not_of('x') != std::string::npos)
        {
            throw std::runtime_error("incorrect HTTP/3 response");
        }
        if (finished < end)
        {
            ++latencies[std::chrono::duration_cast<std::chrono::microseconds>(finished - start).count()];
        }
    }
}

pace::task<void> h3_session(
    pace::io_context& io,
    const pace::tls::config& settings,
    std::uint16_t port,
    std::size_t size,
    unsigned streams,
    clock_type::time_point end,
    histogram& latencies
)
{
    auto transport = co_await pace::quic::connect(io, settings, {"127.0.0.1", port}, "localhost");
    pace::http3::limits limits;
    limits.max_requests_per_connection = 10'000'000;
    pace::http3::connection connection(std::move(transport), "localhost", limits);
    const auto path = "/" + std::to_string(size) + ".bin";
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            for (unsigned i = 0; i < streams; ++i)
            {
                (void)group.spawn(h3_stream(connection, path, size, end, latencies));
            }
            co_return;
        }
    );
    connection.close();
}

void load_h3(char** argv)
{
    const auto port = static_cast<std::uint16_t>(std::stoul(argv[2]));
    const auto size = std::stoul(argv[3]);
    const auto seconds = std::stoul(argv[4]);
    const auto connections = std::stoul(argv[5]);
    const auto threads = std::stoul(argv[6]);
    const auto streams = static_cast<unsigned>(std::stoul(argv[7]));
    pace::tls::config settings;
    settings.alpn = {"h3"};
    settings.groups = {pace::crypto::named_group::x25519};
    settings.tls13_ciphers = {pace::crypto::cipher::aes_128_gcm};
    pace::tls::load_verify_file(settings, argv[8]);
    std::vector<histogram> latencies(connections);
    std::vector<std::exception_ptr> errors(threads);
    const auto end = clock_type::now() + std::chrono::seconds(seconds);
    {
        std::vector<std::jthread> clients;
        for (std::size_t index = 0; index < threads; ++index)
        {
            clients.emplace_back(
                [&, index]
                {
                    try
                    {
                        pace::run(
                            [&](pace::io_context& io) -> pace::task<void>
                            {
                                co_await pace::with_task_group(
                                    [&](pace::task_group& group) -> pace::task<void>
                                    {
                                        for (std::size_t j = index; j < connections; j += threads)
                                        {
                                            (void)group.spawn(h3_session(io, settings, port, size, streams, end, latencies[j]));
                                        }
                                        co_return;
                                    }
                                );
                            }
                        );
                    }
                    catch (...)
                    {
                        errors[index] = std::current_exception();
                    }
                }
            );
        }
    }

    for (const auto& error : errors)
    {
        if (error)
        {
            std::rethrow_exception(error);
        }
    }
    histogram total;
    for (const auto& connection : latencies)
    {
        for (const auto& [us, count] : connection)
        {
            total[us] += count;
        }
    }
    for (const auto& [us, count] : total)
    {
        std::cout << us << ',' << count << '\n';
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 9 && std::string_view(argv[1]) == "h3-load")
        {
            load_h3(argv);
        }
        else if (argc == 4 || argc == 6 || argc == 9)
        {
            serve(argc, argv);
        }
        else
        {
            throw std::invalid_argument("use MODE PORT WORKERS [CERT KEY [VERSION GROUP full|resumed]]");
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
