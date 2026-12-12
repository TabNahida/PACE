#include <pace/runtime/io_context.hpp>
#include "profile_probe.hpp"
#include "runtime/resource_limits.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
using profile = pace::resource_profile;
constexpr std::size_t frames = 1024;
constexpr std::size_t trials = 64;
constexpr std::size_t bursts = 16;
constexpr std::size_t posts = 64;
constexpr auto interval = 2ms;

struct measurement
{
    std::chrono::nanoseconds frame_time{};
    profile_probe::cost cost;
    std::size_t retained{};
    std::size_t reused{};
    std::size_t delivered{};
    std::size_t wake_requests{};
    std::array<std::int64_t, 100> late_ns{};
};

pace::task<std::size_t> child(std::size_t i)
{
    co_return i;
}

pace::task<void> measure(pace::io_context& io, measurement& result)
{
    // All children coexist before any of them can return storage to this reactor's cache.
    std::vector<pace::task<std::size_t>> batch;
    batch.reserve(frames);
    profile_probe::cost before_frames;
    for (std::size_t trial = 0; trial <= trials; ++trial)
    {
        if (trial == 1)
        {
            before_frames = profile_probe::cost::sample();
        }
        const auto before = pace::detail::retained_frame_bytes();
        const auto start = clock_type::now();
        for (std::size_t i = 0; i < frames; ++i)
        {
            batch.push_back(child(i));
        }
        const auto remaining = pace::detail::retained_frame_bytes();
        std::size_t sum = 0;
        for (auto& task : batch)
        {
            sum += co_await std::move(task);
        }
        batch.clear();
        const auto elapsed = clock_type::now() - start;
        result.retained = pace::detail::retained_frame_bytes();
        if (sum != frames * (frames - 1) / 2 || remaining > before
            || result.retained > pace::detail::limits_for(io.profile()).frame_cache_bytes)
        {
            throw std::runtime_error("invalid task result or frame cache accounting");
        }
        if (trial != 0)
        {
            result.frame_time += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
            result.reused += before - remaining;
        }
        co_await io.yield();
    }

    result.cost = before_frames.elapsed();
    // Keep the reactor inside this coroutine until the producer finishes each burst.
    // No foreign post can race a blocking poll, so all wake requests here are avoidable.
    const auto initial = pace::detail::inbox_wake_count(io);
    for (std::size_t burst = 0; burst < bursts; ++burst)
    {
        std::exception_ptr failure;
        std::thread producer(
            [&]
            {
                try
                {
                    for (std::size_t i = 0; i < posts; ++i)
                    {
                        io.post([&result] { ++result.delivered; });
                    }
                }
                catch (...)
                {
                    failure = std::current_exception();
                }
            }
        );
        producer.join();
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        co_await io.yield();
        if (result.delivered != (burst + 1) * posts)
        {
            throw std::runtime_error("incomplete inbox burst");
        }
    }
    result.wake_requests = pace::detail::inbox_wake_count(io) - initial;

    for (auto& delay : result.late_ns)
    {
        const auto due = clock_type::now() + interval;
        co_await io.sleep_for(interval);
        delay = std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() - due).count();
        if (delay < 0)
        {
            throw std::runtime_error("timer resumed early");
        }
    }
    io.stop();
}

void run(profile selected)
{
    measurement result;
    pace::io_context io(pace::io_backend::automatic, selected);
    io.spawn(measure(io, result));
    io.run();
    std::sort(result.late_ns.begin(), result.late_ns.end());
    std::cout << R"({"profile":")" << pace::to_string(selected) << R"(","backend":")" << pace::to_string(io.backend())
              << R"(","frames_per_batch":)" << frames << R"(,"batches":)" << trials << R"(,"frames_ns":)"
              << result.frame_time.count() << R"(,"cache_limit_bytes":)"
              << pace::detail::limits_for(selected).frame_cache_bytes << R"(,"cache_retained_bytes":)"
              << result.retained << R"(,"cache_reused_bytes":)" << result.reused << R"(,"bursts":)" << bursts
              << R"(,"delivered":)" << result.delivered << R"(,"busy_wake_requests":)" << result.wake_requests
              << R"(,"interval_ms":)" << interval.count() << R"(,"timers":)" << result.late_ns.size()
              << R"(,"late_p50_ns":)" << result.late_ns[49] << R"(,"late_p99_ns":)" << result.late_ns[98] << result.cost
              << "}\n";
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        for (auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
        {
            if (argc == 1 || (argc == 2 && argv[1] == pace::to_string(selected)))
            {
                run(selected);
                if (argc == 2)
                {
                    return 0;
                }
            }
        }
        if (argc != 1)
        {
            throw std::invalid_argument("usage: pace_resource_profiles [throughput|low-memory|low-cpu|balanced]");
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
