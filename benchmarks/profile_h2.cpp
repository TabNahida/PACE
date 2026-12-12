// Both endpoints use the selected policy. Sample with all connections open, before the bulk transfers.
#include <pace/http2/protocol.hpp>
#include <pace/runtime/task_group.hpp>
#include "profile_probe.hpp"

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
constexpr std::size_t connections = 96;
constexpr std::size_t window = 16;
constexpr std::size_t requests = connections * 32;
constexpr std::size_t bulk_bytes = 130 * 1024 + 7;
static_assert(requests % window == 0);

pace::task<pace::http::response> echo(pace::http::request request)
{
    co_return pace::http::response{.body = std::move(request.body)};
}

pace::task<void> exchange(pace::http2::connection& client, std::size_t id, std::size_t size, std::int64_t& ns)
{
    std::string body(size, static_cast<char>('a' + id % 26));
    body.replace(0, 8, std::to_string(10000000 + id));
    pace::http::request request{.method = "POST", .target = "/", .body = body};
    const auto start = timer::now();
    const auto reply = co_await client.request(std::move(request));
    ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - start).count();
    if (reply.status != 200 || reply.version != "HTTP/2" || reply.body != body)
    {
        throw std::runtime_error("HTTP/2 loopback mismatch");
    }
}

pace::task<void> measure(pace::io_context& io)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    std::vector<pace::http2::connection> clients;
    clients.reserve(connections);
    std::int64_t ignored{};
    for (std::size_t i = 0; i < connections; ++i)
    {
        auto stream = co_await pace::tcp::connect(listener.local_endpoint());
        auto server = co_await listener.accept();
        stream.set_no_delay();
        server.set_no_delay();
        io.spawn(pace::http2::serve_connection(std::move(server), echo));
        clients.emplace_back(std::move(stream), "localhost");
        co_await exchange(clients.back(), i, 64, ignored);
    }
    listener.close();
    co_await io.yield();
    const auto resident = profile_probe::resident_bytes(false);
    std::vector<std::int64_t> latency(requests);
    const auto before = profile_probe::cost::sample();
    const auto start = timer::now();
    for (std::size_t first = 0; first < requests; first += window)
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                for (auto i = first; i < first + window; ++i)
                {
                    (void)group.spawn(exchange(clients[i % connections], i + connections, 64, latency[i]));
                }
                co_return;
            }
        );
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - start).count();
    const auto cost = before.elapsed();
    // Cross multiple full reads and HTTP/2 DATA frames on every connection after reuse.
    const auto bulk_cpu = profile_probe::cost::sample();
    const auto bulk_start = timer::now();
    for (std::size_t i = 0; i < connections; ++i)
    {
        co_await exchange(clients[i], i, bulk_bytes, ignored);
    }
    const auto bulk_seconds = std::chrono::duration<double>(timer::now() - bulk_start).count();
    const auto bulk_cost = bulk_cpu.elapsed();
    co_await io.yield();
    const auto after_bulk = profile_probe::resident_bytes(false);
    for (auto& client : clients)
    {
        client.close();
    }
    std::sort(latency.begin(), latency.end());
    if (latency.front() <= 0 || seconds <= 0 || bulk_seconds <= 0)
    {
        throw std::runtime_error("incomplete HTTP/2 loopback measurement");
    }
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","connections":)" << connections << R"(,"window":)" << window
              << R"(,"requests":)" << requests << R"(,"resident_bytes":)" << resident << R"(,"requests_per_second":)"
              << requests / seconds << R"(,"p50_ns":)" << latency[(requests - 1) / 2] << R"(,"p99_ns":)"
              << latency[(requests * 99 + 99) / 100 - 1] << R"(,"bulk_bytes_per_second":)"
              << (connections * bulk_bytes * 2) / bulk_seconds << R"(,"resident_after_bulk_bytes":)" << after_bulk
              << R"(,"bulk_cpu_ns":)" << bulk_cost.cpu_ns << R"(,"bulk_payload_bytes":)" << connections * bulk_bytes * 2
              << cost << R"(,"verified":true})" << '\n';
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
            pace::io_context io(pace::io_backend::automatic, selected);
            auto watchdog =
                io.call_after(std::chrono::seconds(20), [] { throw std::runtime_error("HTTP/2 probe timed out"); });
            io.spawn(measure(io));
            io.run();
        }
    );
}
