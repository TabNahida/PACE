// WebSocket echo on live TCP connections. Read process RSS before, during and after a large-message burst.
#include <pace/websocket/stream.hpp>
#include "profile_probe.hpp"
#include "websocket/buffer_access.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using timer = std::chrono::steady_clock;
namespace ws = pace::websocket;
constexpr std::size_t connections = 96;
constexpr std::size_t requests = connections * 32;
constexpr std::size_t bulk_bytes = 60000;
constexpr std::size_t small_bytes = 64;
constexpr std::size_t recovery = 4;

struct snapshot
{
    std::size_t measured = 0;
    std::size_t capacity = 0;
};

pace::task<void> echo(pace::tcp::stream transport, snapshot& result)
{
    auto socket = co_await ws::accept(std::move(transport));
    std::size_t received = 0;
    while (auto value = co_await socket.receive())
    {
        // Each connection first carries one warmup and one large message. Observe the storage of the fourth
        // subsequent small payload, just before sending it back and recycling the same storage.
        if (++received == 2 + recovery)
        {
            result.capacity += std::get<std::vector<std::byte>>(value->payload).capacity();
            ++result.measured;
        }
        co_await socket.send(std::move(*value));
    }
}

pace::task<std::int64_t> exchange(ws::stream& client, std::size_t sequence, std::size_t size)
{
    std::string data(size, 'w');
    data.replace(0, 8, std::to_string(10000000 + sequence));
    const auto start = timer::now();
    co_await client.send_binary(pace::as_bytes(data));
    const auto reply = co_await client.receive();
    const auto elapsed = timer::now() - start;
    if (!reply || reply->type() != ws::message_type::binary
        || pace::as_string_view(std::get<std::vector<std::byte>>(reply->payload)) != data)
    {
        throw std::runtime_error("WebSocket loopback mismatch");
    }
    co_return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
}

pace::task<void> measure(pace::io_context& io, snapshot& result)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    std::vector<ws::stream> clients;
    clients.reserve(connections);
    std::size_t sequence = 0;
    for (std::size_t i = 0; i < connections; ++i)
    {
        auto stream = co_await pace::tcp::connect(listener.local_endpoint());
        auto server = co_await listener.accept();
        stream.set_no_delay();
        server.set_no_delay();
        io.spawn(echo(std::move(server), result));
        clients.push_back(co_await ws::upgrade(std::move(stream), "localhost"));
        (void)co_await exchange(clients.back(), sequence++, small_bytes);
    }
    listener.close();
    const auto resident = profile_probe::resident_bytes(false);
    auto send_buffers = [&]
    {
        std::size_t bytes = 0;
        for (const auto& client : clients)
        {
            bytes += ws::detail::buffer_access::output_capacity(client);
        }
        return bytes;
    };
    const auto bulk_cpu = profile_probe::cost::sample();
    const auto bulk_start = timer::now();
    for (auto& client : clients)
    {
        (void)co_await exchange(client, sequence++, bulk_bytes);
    }
    const auto bulk_seconds = std::chrono::duration<double>(timer::now() - bulk_start).count();
    const auto bulk_cost = bulk_cpu.elapsed();
    constexpr auto bulk_payload = connections * bulk_bytes * 2;
    const auto after_bulk = profile_probe::resident_bytes(false);
    std::size_t read_bulk = 0;
    for (const auto& client : clients)
    {
        read_bulk += ws::detail::buffer_access::input_capacity(client);
    }
    const auto send_bulk = send_buffers();
    std::size_t send_first = 0;
    for (std::size_t i = 0; i < recovery; ++i)
    {
        for (auto& client : clients)
        {
            (void)co_await exchange(client, sequence++, small_bytes);
        }
        if (i == 0)
        {
            send_first = send_buffers();
        }
    }
    const auto after_small = profile_probe::resident_bytes(false);
    const auto send_small = send_buffers();
    std::vector<std::int64_t> latency(requests);
    const auto before = profile_probe::cost::sample();
    const auto start = timer::now();
    for (std::size_t i = 0; i < requests; ++i)
    {
        latency[i] = co_await exchange(clients[i % connections], sequence++, small_bytes);
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - start).count();
    const auto cost = before.elapsed();
    constexpr auto repeated = connections * 8;
    std::vector<std::int64_t> large(repeated);
    const auto repeat_cpu = profile_probe::cost::sample();
    const auto repeat_start = timer::now();
    for (std::size_t i = 0; i < repeated; ++i)
    {
        large[i] = co_await exchange(clients[i % connections], sequence++, bulk_bytes);
    }
    const auto repeat_seconds = std::chrono::duration<double>(timer::now() - repeat_start).count();
    const auto repeat_cost = repeat_cpu.elapsed();
    const auto repeat_rss = profile_probe::resident_bytes(false);
    std::sort(large.begin(), large.end());
    for (auto& client : clients)
    {
        if (!(co_await client.close_gracefully(1000, {}, std::chrono::seconds(1))))
        {
            throw std::runtime_error("WebSocket close failed");
        }
    }
    std::sort(latency.begin(), latency.end());
    if (result.measured != connections || result.capacity < small_bytes * connections || seconds <= 0
        || latency.front() <= 0)
    {
        throw std::runtime_error("incomplete WebSocket measurement");
    }
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","connections":)" << connections << R"(,"requests":)" << requests
              << R"(,"bulk_bytes":)" << bulk_bytes << R"(,"small_bytes":)" << small_bytes << R"(,"recovery_frames":)"
              << recovery << R"(,"resident_bytes":)" << resident << R"(,"resident_after_bulk_bytes":)" << after_bulk
              << R"(,"bulk_cpu_ns":)" << bulk_cost.cpu_ns << R"(,"bulk_payload_bytes":)" << bulk_payload
              << R"(,"bulk_bytes_per_second":)" << bulk_payload / bulk_seconds << R"(,"read_bulk_bytes":)" << read_bulk
              << R"(,"send_bulk_bytes":)" << send_bulk << R"(,"send_first_bytes":)" << send_first
              << R"(,"send_small_bytes":)" << send_small << R"(,"resident_after_small_bytes":)" << after_small
              << R"(,"retained_capacity_bytes":)" << result.capacity << R"(,"requests_per_second":)"
              << requests / seconds << R"(,"p50_ns":)" << latency[(requests - 1) / 2] << R"(,"p99_ns":)"
              << latency[(requests * 99 + 99) / 100 - 1] << cost << R"(,"repeat_requests":)" << repeated
              << R"(,"repeat_cpu_ns":)" << repeat_cost.cpu_ns << R"(,"repeat_resident_bytes":)" << repeat_rss
              << R"(,"repeat_requests_per_second":)" << repeated / repeat_seconds << R"(,"repeat_p50_ns":)"
              << large[(repeated - 1) / 2] << R"(,"repeat_p99_ns":)" << large[(repeated * 99 + 99) / 100 - 1]
              << R"(,"verified":true})" << '\n';
    io.stop();
}
} // namespace

int main(int argc, char** argv)
{
    return profile_probe::run(
        argc,
        argv,
        [](pace::resource_profile selected)
        {
            snapshot result;
            pace::io_context io(pace::io_backend::automatic, selected);
            auto watchdog =
                io.call_after(std::chrono::seconds(20), [] { throw std::runtime_error("WebSocket probe timed out"); });
            io.spawn(measure(io, result));
            io.run();
        }
    );
}
