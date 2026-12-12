// One profile per process: peak RSS includes both loopback sockets, the reactor and all retained packets.
#include <pace/net/udp.hpp>
#include "profile_probe.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using clock_type = std::chrono::steady_clock;
using profile = pace::resource_profile;
constexpr std::size_t warmup = 32;
constexpr std::size_t samples = 1024;
constexpr std::size_t immediate = 8192;
using payload = std::array<std::byte, 64>;

payload message(std::size_t sequence)
{
    payload bytes{};
    bytes.fill(static_cast<std::byte>(sequence & 255));
    bytes.front() = static_cast<std::byte>(sequence >> 8);
    return bytes;
}

struct measurement
{
    std::vector<pace::udp::packet> retained;
    std::array<std::int64_t, samples> latency_ns{};
    double seconds{};
    profile_probe::cost cost;
    profile_probe::cost immediate_cost;
};

pace::task<void> measure(pace::io_context& io, measurement& result)
{
    auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
    auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
    const auto source = sender.local_endpoint();
    const auto target = receiver.local_endpoint();
    result.retained.reserve(samples);
    // One packet outstanding at a time. Measure send through owned receive, without queue drops or retries.
    profile_probe::cost cpu;
    auto start = clock_type::now();
    for (std::size_t i = 0; i < warmup + immediate + samples; ++i)
    {
        if (i == warmup)
        {
            cpu = profile_probe::cost::sample();
        }
        if (i == warmup + immediate)
        {
            result.immediate_cost = cpu.elapsed();
            cpu = profile_probe::cost::sample();
            start = clock_type::now();
        }
        const auto bytes = message(i);
        const auto before = clock_type::now();
        const auto sent = co_await sender.send_to(bytes, target);
        auto packet = co_await receiver.receive();
        const auto elapsed = clock_type::now() - before;
        if (sent != bytes.size() || packet.truncated || packet.sender.port != source.port
            || packet.sender.address != source.address || !std::ranges::equal(bytes, packet.data))
        {
            throw std::runtime_error("UDP loopback packet mismatch");
        }
        if (i >= warmup + immediate)
        {
            result.latency_ns[i - warmup - immediate] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            result.retained.push_back(std::move(packet));
        }
    }
    result.seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    result.cost = cpu.elapsed();
    io.stop();
}

void run(profile selected)
{
    measurement result;
    pace::io_context io(pace::io_backend::automatic, selected);
    auto watchdog = io.call_after(std::chrono::seconds(20), [&] { io.stop(); });
    io.spawn(measure(io, result));
    io.run();
    if (result.retained.size() != samples || result.seconds <= 0)
    {
        throw std::runtime_error("incomplete UDP loopback measurement");
    }
    std::size_t capacity = 0;
    for (std::size_t i = 0; i < samples; ++i)
    {
        const auto& bytes = result.retained[i].data;
        if (!std::ranges::equal(bytes, message(i + warmup + immediate)))
        {
            throw std::runtime_error("retained UDP payload changed");
        }
        capacity += bytes.capacity();
    }
    std::sort(result.latency_ns.begin(), result.latency_ns.end());
    const auto peak = profile_probe::resident_bytes(true);
    std::cout << R"({"profile":")" << pace::to_string(selected) << R"(","backend":")" << pace::to_string(io.backend())
              << R"(","packets":)" << samples << R"(,"payload_bytes":)" << payload{}.size()
              << R"(,"retained_capacity_bytes":)" << capacity << R"(,"peak_rss_bytes":)" << peak
              << R"(,"packets_per_second":)" << samples / result.seconds << R"(,"p50_ns":)"
              << result.latency_ns[(samples - 1) / 2] << R"(,"p99_ns":)"
              << result.latency_ns[(samples * 99 + 99) / 100 - 1] << result.cost << R"(,"immediate_packets":)"
              << immediate << R"(,"immediate_cpu_ns":)" << result.immediate_cost.cpu_ns << R"(,"verified":true})"
              << '\n';
}
} // namespace

int main(int argc, char** argv)
{
    return profile_probe::run(argc, argv, run);
}
