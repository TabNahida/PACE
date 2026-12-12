// Count client send() calls for one burst of queued DNS-over-TCP transactions on loopback.
#include <pace/runtime/task_group.hpp>
#include "dns/tcp_pipeline.hpp"
#include "profile_probe.hpp"
#include "runtime/profiling.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>

namespace
{
using namespace std::chrono_literals;
static_assert(pace::profiling::enabled, "build this probe with --profiling=y");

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
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    const auto endpoint = listener.local_endpoint();
    pace::dns::tcp_pipeline pool;
    const auto question = pace::dns::wire::encode("batch.test", pace::dns::record_type::a, false, false);
    const auto frame_size = question.packet.size() + 2;
    std::uint64_t calls = 0;
    const auto before = pace::profiling::snapshot()[send].calls;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            for (std::size_t i = 0; i < queries; ++i)
            {
                (void)group.spawn(pool.exchange(endpoint, question, true, 1s));
            }
            auto stream = co_await listener.accept();
            auto frames = co_await stream.read_exact(queries * frame_size);
            // All requests have arrived, and the server hasn't issued a send yet.
            calls = pace::profiling::snapshot()[send].calls - before;
            for (std::size_t offset = 0; offset < frames.size(); offset += frame_size)
            {
                frames[offset + 4] |= std::byte{0x80}; // QR = response, no answer records.
            }
            co_await stream.write_all(frames);
        }
    );
    if (!calls)
    {
        throw std::runtime_error("no DNS sends recorded");
    }
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","queries":)" << queries << R"(,"send_calls":)" << calls << "}\n";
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
