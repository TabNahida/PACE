// Two workers forward descriptors and return credits. No network, spin loops or sleeps on either worker.
#include <pace/runtime/runtime.hpp>
#include "profile_probe.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#endif
#ifdef __APPLE__
#include <unistd.h>

#include <libproc.h>
#endif

namespace
{
using namespace std::chrono_literals;
using timer = std::chrono::steady_clock;
using samples = std::vector<std::int64_t>;
constexpr auto quiet = 5ms;
constexpr std::size_t epochs = 128;
constexpr std::size_t window = 32;
constexpr std::size_t per_epoch = 1 + 1024; // First send a single probe, then fill the window on its acknowledgement.
constexpr std::size_t total = epochs * per_epoch;

struct usage
{
    std::optional<std::int64_t> cpu_ns, voluntary, involuntary, interrupts;
};

usage sample()
{
    usage result;
#ifndef _WIN32
    rusage data{};
    if (getrusage(RUSAGE_SELF, &data) != 0)
    {
        throw std::runtime_error("getrusage failed");
    }
    const auto ns = [](timeval t)
    { return static_cast<std::int64_t>(t.tv_sec) * 1'000'000'000 + static_cast<std::int64_t>(t.tv_usec) * 1000; };
    result.cpu_ns = ns(data.ru_utime) + ns(data.ru_stime);
    result.voluntary = data.ru_nvcsw;
    result.involuntary = data.ru_nivcsw;
#endif
#ifdef __APPLE__
    rusage_info_v0 info{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t*>(&info)) == 0)
    {
        result.interrupts = static_cast<std::int64_t>(info.ri_interrupt_wkups);
    }
#endif
    return result;
}

std::string delta(std::optional<std::int64_t> before, std::optional<std::int64_t> after)
{
    return before && after && *after >= *before ? std::to_string(*after - *before) : "null";
}

std::int64_t elapsed(timer::time_point start)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - start).count();
}

std::int64_t percentile(const samples& sorted, std::size_t percent)
{
    return sorted.at((sorted.size() * percent + 99) / 100 - 1);
}

struct forwarding
{
    pace::runtime workers;
    pace::io_context& source = workers.context(0);
    pace::io_context& destination = workers.context(1);
    pace::io_context::timer_handle next;
    // Each worker writes only its own counter and sample vector. Aggregate after both workers have returned.
    std::size_t submitted = 0, acknowledged = 0;
    samples backward = samples(total);
    std::size_t received = 0;
    samples forward = samples(total);
    usage before, after;
    timer::time_point start{};
    std::int64_t wall_ns = 0;

    explicit forwarding(pace::resource_profile profile)
        : workers(2, pace::io_backend::automatic, profile)
    {
    }

    void schedule_probe()
    {
        next = source.call_after(quiet, [this] { send(); });
    }

    void send()
    {
        const auto id = submitted++;
        destination.post(
            [this, id, sent = timer::now()]
            {
                if (id != received++ || id >= total)
                {
                    throw std::runtime_error("out-of-order descriptor");
                }
                forward[id] = elapsed(sent);
                source.post([this, id, dispatched = timer::now()] { acknowledge(id, dispatched); });
            }
        );
    }

    void acknowledge(std::size_t id, timer::time_point dispatched)
    {
        if (id != acknowledged++)
        {
            throw std::runtime_error("out-of-order acknowledgement");
        }
        backward[id] = elapsed(dispatched);
        if (acknowledged == total)
        {
            wall_ns = elapsed(start);
            after = sample();
            workers.stop();
        }
        else if (acknowledged % per_epoch == 0)
        {
            schedule_probe();
        }
        else
        {
            const auto end = (acknowledged / per_epoch + 1) * per_epoch;
            while (submitted < end && submitted - acknowledged < window)
            {
                send();
            }
        }
    }

    void run()
    {
        auto watchdog = source.call_after(10s, [] { throw std::runtime_error("forwarding timed out"); });
        auto begin = source.call_after(
            2ms,
            [this]
            {
                before = sample();
                start = timer::now();
                schedule_probe();
            }
        );
        workers.run_on_current_thread();
        if (submitted != total || received != total || acknowledged != total || wall_ns <= 0)
        {
            throw std::runtime_error("incomplete forwarding");
        }
        samples idle;
        samples busy;
        for (std::size_t id = 0; id < total; ++id)
        {
            if (id % per_epoch == 0)
            {
                idle.push_back(forward[id]);
            }
            else
            {
                busy.push_back(forward[id]);
                busy.push_back(backward[id]);
            }
        }
        forward.insert(forward.end(), backward.begin(), backward.end());
        std::sort(forward.begin(), forward.end());
        std::sort(idle.begin(), idle.end());
        std::sort(busy.begin(), busy.end());
        const auto requests = pace::detail::inbox_wake_count(source) + pace::detail::inbox_wake_count(destination);
        std::cout << R"({"profile":")" << pace::to_string(source.profile()) << R"(","backend":")"
                  << pace::to_string(source.backend()) << R"(","epochs":)" << epochs << R"(,"window":)" << window
                  << R"(,"idle_ms":)" << quiet.count() << R"(,"callbacks":)" << received + acknowledged
                  << R"(,"wall_ns":)" << wall_ns << R"(,"cpu_ns":)" << delta(before.cpu_ns, after.cpu_ns)
                  << R"(,"voluntary_cs":)" << delta(before.voluntary, after.voluntary) << R"(,"involuntary_cs":)"
                  << delta(before.involuntary, after.involuntary) << R"(,"interrupt_wakeups":)"
                  << delta(before.interrupts, after.interrupts) << R"(,"inbox_wake_requests":)" << requests
                  << R"(,"latency_p50_ns":)" << percentile(forward, 50) << R"(,"latency_p99_ns":)"
                  << percentile(forward, 99) << R"(,"idle_p99_ns":)" << percentile(idle, 99) << R"(,"busy_p99_ns":)"
                  << percentile(busy, 99) << "}\n";
    }
};
} // namespace

int main(int argc, char** argv)
{
    return profile_probe::run(argc, argv, [](pace::resource_profile profile) { forwarding(profile).run(); });
}
