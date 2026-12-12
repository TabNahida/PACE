// Count sends with profiling enabled, or measure CPU per query over a persistent TCP connection.
#include <pace/runtime/task_group.hpp>
#include "dns/tcp_pipeline.hpp"
#include "profile_probe.hpp"
#include "runtime/profiling.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>

namespace
{
using namespace std::chrono_literals;

// Completion backends bypass the send() instrumentation.
#ifdef _WIN32
constexpr auto backend = pace::io_backend::wsapoll;
#elif defined(__linux__)
constexpr auto backend = pace::io_backend::epoll;
#else
constexpr auto backend = pace::io_backend::kqueue;
#endif

pace::task<void> measure(pace::io_context& io)
{
    constexpr std::size_t queries = 64;
    constexpr auto send = static_cast<std::size_t>(pace::profiling::stage::send);
    constexpr auto recv = static_cast<std::size_t>(pace::profiling::stage::recv);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    const auto endpoint = listener.local_endpoint();
    pace::dns::tcp_pipeline pool;
    const auto question = pace::dns::wire::encode("batch.test", pace::dns::record_type::a, false, false);
    const auto frame_size = question.packet.size() + 2;
    std::optional<pace::tcp::stream> stream;
    std::uint64_t calls = 0, reply_start = 0;
    profile_probe::latency_samples latency;
    auto lookup = [&]() -> pace::task<void>
    {
        const auto sent = std::chrono::steady_clock::now();
        (void)co_await pool.exchange(endpoint, question, true, 5s);
        latency.record(sent);
    };
    auto batch = [&]() -> pace::task<void>
    {
        const auto before = pace::profiling::snapshot()[send].calls;
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                for (std::size_t i = 0; i < queries; ++i)
                {
                    if constexpr (pace::profiling::enabled)
                    {
                        (void)group.spawn(pool.exchange(endpoint, question, true, 5s));
                    }
                    else
                    {
                        (void)group.spawn(lookup());
                    }
                }
                if (!stream)
                {
                    stream.emplace(co_await listener.accept());
                    stream->set_no_delay();
                }
                auto frames = co_await stream->read_exact(queries * frame_size);
                // All requests have arrived, and the server hasn't issued a send yet.
                calls = pace::profiling::snapshot()[send].calls - before;
                for (std::size_t offset = 0; offset < frames.size(); offset += frame_size)
                {
                    frames[offset + 4] |= std::byte{0x80};
                }
                // The server performs no more reads until all answers have been decoded.
                reply_start = pace::profiling::snapshot()[recv].calls;
                co_await stream->write_all(frames);
            }
        );
    };
    co_await batch();
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","queries":)" << queries;
    if constexpr (pace::profiling::enabled)
    {
        const auto reads = pace::profiling::snapshot()[recv].calls - reply_start;
        if (!calls || !reads)
        {
            throw std::runtime_error("no DNS socket calls recorded");
        }
        std::cout << R"(,"send_calls":)" << calls << R"(,"reply_recv_calls":)" << reads;
    }
    else
    {
        constexpr unsigned batches = 64;
        latency.samples.clear();
        latency.samples.reserve(batches * queries);
        const auto cpu = profile_probe::cost::sample();
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < batches; ++i)
        {
            co_await batch();
        }
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto cost = cpu.elapsed();
        std::cout << R"(,"batches":)" << batches << R"(,"queries_per_second":)" << batches * queries / seconds << cost;
        latency.report(batches * queries);
    }
    std::cout << "}\n";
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
            pace::io_context io(backend, selected);
            auto watchdog = io.call_after(10s, [] { throw std::runtime_error("DNS probe timed out"); });
            io.spawn(measure(io));
            io.run();
        }
    );
}
