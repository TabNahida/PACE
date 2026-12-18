// Loopback benchmark. Only download-server and download-client use separate processes.
#include <pace/quic/connection.hpp>
#include <pace/runtime.hpp>
#include "profile_probe.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

#ifdef __APPLE__
#include <sys/resource.h>
#endif

using namespace pace;
using Clock = std::chrono::steady_clock;
constexpr size_t bulk = 32 * 1024 * 1024;
constexpr size_t chunk = 16384;
constexpr int samples = 1024, warmup = 32;

task<void> read_checked(quic::stream& s, size_t remaining, char expected)
{
    std::array<char, chunk> buffer;
    while (remaining)
    {
        auto n = co_await s.read_some(as_writable_bytes(std::span(buffer).first(std::min(remaining, buffer.size()))));
        if (!n || !std::all_of(buffer.begin(), buffer.begin() + n, [expected](char c) { return c == expected; }))
        {
            throw std::runtime_error("payload mismatch or early FIN");
        }
        remaining -= n;
    }
}

task<void> server(quic::listener& listener, bool latency)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    if (latency)
    {
        for (int i = 0; i < samples + warmup; ++i)
        {
            co_await read_checked(stream, 64, 'x');
            co_await stream.write_all(as_bytes("a"));
        }
    }
    else
    {
        for (auto size : {chunk * 64, bulk})
        {
            co_await read_checked(stream, size, 'x');
            co_await stream.write_all(as_bytes("a"));
        }
    }
    co_await stream.drain();
}

task<void> client(quic::connection& connection, udp::endpoint peer, bool latency)
{
    co_await connection.connect(peer, "localhost");
    auto stream = co_await connection.open_stream();
    const std::string bytes(latency ? 64 : chunk, 'x');
    std::vector<double> rtt;
    if (latency)
    {
        rtt.reserve(samples);
        for (int i = -warmup; i < samples; ++i)
        {
            auto start = Clock::now();
            co_await stream.write_all(as_bytes(bytes));
            co_await read_checked(stream, 1, 'a');
            if (i >= 0)
            {
                rtt.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
            }
        }
        std::sort(rtt.begin(), rtt.end());
        std::cout << rtt[(samples * 50 + 99) / 100 - 1] << ',' << rtt[(samples * 99 + 99) / 100 - 1];
    }
    else
    {
        for (auto size : {chunk * 64, bulk})
        {
            auto start = Clock::now();
            for (size_t sent = 0; sent < size; sent += chunk)
            {
                co_await stream.write_all(as_bytes(bytes));
            }
            co_await read_checked(stream, 1, 'a');
            if (size == bulk)
            {
                std::cout << (bulk / 1048576.) / std::chrono::duration<double>(Clock::now() - start).count();
            }
        }
    }
    connection.context().stop();
}

namespace
{
constexpr std::size_t download_bytes = 64 * 1024 * 1024;
constexpr std::size_t write_size = 64 * 1024;
constexpr int trials = 10;

task<void> download_server(quic::listener& listener, bool separate)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    for (int i = 0; i <= trials; ++i)
    {
        if (separate && i)
        {
            stream = co_await connection.accept_stream();
        }
        co_await read_checked(stream, 1, 'g');
        const std::string payload(write_size, static_cast<char>('a' + i));
        const auto before = connection.statistics();
        const auto cpu = profile_probe::cost::sample();
        const auto start = Clock::now();
        for (std::size_t sent = 0; sent < download_bytes; sent += write_size)
        {
            co_await stream.write_all(as_bytes(payload));
        }
        if (separate)
        {
            stream.finish_write();
        }
        // The peer confirms receipt only after validating every byte.
        co_await read_checked(stream, 1, 'k');
        const auto seconds = std::chrono::duration<double>(Clock::now() - start).count();
        const auto cost = cpu.elapsed();
        const auto after = connection.statistics();
        if (i)
        {
            std::cout << R"({"trial":)" << i << R"(,"bytes":)" << download_bytes << R"(,"write_bytes":)" << write_size
                      << R"(,"mib_per_second":)" << download_bytes / 1048576.0 / seconds << R"(,"packets_sent":)"
                      << after.packets_sent - before.packets_sent << R"(,"packets_lost":)"
                      << after.packets_lost - before.packets_lost << R"(,"packets_received":)"
                      << after.packets_received - before.packets_received << R"(,"path_mtu":)" << after.path_mtu
                      << R"(,"cwnd_bytes":)" << after.congestion_window << R"(,"srtt_us":)"
                      << after.smoothed_rtt.count() << R"(,"pacing_bytes_per_second":)" << after.pacing_rate << cost
                      << "}\n";
        }
    }
    if (separate)
    {
        // Let the client's last confirmation be acknowledged outside the timed interval.
        co_await connection.context().sleep_for(std::chrono::milliseconds(100));
    }
    connection.context().stop();
}

task<void> download_client(quic::connection& connection, udp::endpoint peer, bool separate)
{
    co_await connection.connect(peer, "localhost");
    auto stream = co_await connection.open_stream();
    for (int i = 0; i <= trials; ++i)
    {
        if (separate && i)
        {
            stream = co_await connection.open_stream();
        }
        co_await stream.write_all(as_bytes("g"));
        co_await read_checked(stream, download_bytes, static_cast<char>('a' + i));
        co_await stream.write_all(as_bytes("k"));
        if (separate)
        {
            stream.finish_write();
            co_await stream.drain();
        }
    }
    if (separate)
    {
        connection.context().stop();
    }
    else
    {
        co_await stream.drain();
    }
}
} // namespace

int main(int argc, char** argv)
{
    // An optional "ack-frequency" asks the receiver to acknowledge less often
    // (transport_options::request_ack_frequency).
    const auto mode = argc > 1 ? std::string_view(argv[1]) : std::string_view{};
    const bool separate = mode == "download-server" || mode == "download-client";
    std::uint16_t port = 0;
    if (mode == "download-client")
    {
        if (argc != 3)
        {
            return 2;
        }
        const std::string_view argument(argv[2]);
        const auto [end, ec] = std::from_chars(argument.data(), argument.data() + argument.size(), port);
        if (ec != std::errc{} || end != argument.data() + argument.size() || !port)
        {
            return 2;
        }
    }
    else if (
        argc > 3 || (!separate && mode != "download" && mode != "latency" && mode != "bulk")
        || (argc == 3 && std::string_view(argv[2]) != "ack-frequency")
    )
    {
        return 2;
    }
    const bool latency = mode == "latency";
    quic::transport_options transport;
    transport.request_ack_frequency = argc == 3 && !port;
    if (separate)
    {
        transport.initial_max_stream_data = 1024 * 1024;
    }
    io_context io;
    tls::config tls_server, tls_client;
    tls_server.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    // Trust only the test CA. The platform roots would add their memory to the peak RSS this probe reports; the
    // 0.6.1 probe did not load them.
    tls_client.trust =
        pace::crypto::trust_store(pace::crypto::trust_roots::none).with_roots_from_pem_file("tests/certs/ca.pem");
    quic::listener listener(io, {"127.0.0.1", 0}, tls_server, transport);
    quic::connection connection(io, tls_client, transport);
    if (mode == "download" || separate)
    {
        auto timeout =
            io.call_after(std::chrono::seconds(90), [] { throw std::runtime_error("QUIC download timed out"); });
        if (mode == "download-server")
        {
            std::cout << listener.local_endpoint().port << std::endl;
            io.spawn(download_server(listener, true));
        }
        else if (mode == "download-client")
        {
            io.spawn(download_client(connection, {"127.0.0.1", port}, true));
        }
        else
        {
            io.spawn(download_server(listener, false));
            io.spawn(download_client(connection, listener.local_endpoint(), false));
        }
        io.run();
        return 0;
    }
    io.spawn(server(listener, latency));
    io.spawn(client(connection, listener.local_endpoint(), latency));
    io.run();
#ifdef __APPLE__
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
    {
        return 1;
    }
    std::cout << ',' << usage.ru_maxrss / 1024 << '\n';
    return 0;
#else
    // VmHWM starts with this executable's address space (ru_maxrss can
    // include the launcher's pre-exec high-water mark on Linux).
    std::ifstream status("/proc/self/status");
    for (std::string field; status >> field;)
    {
        if (field == "VmHWM:")
        {
            size_t kib;
            if (!(status >> kib))
            {
                return 1;
            }
            std::cout << ',' << kib << '\n';
            return 0;
        }
        std::getline(status, field);
    }
    return 1;
#endif
}
