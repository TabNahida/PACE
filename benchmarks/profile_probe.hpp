#pragma once

#include <pace/runtime/resource_profile.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#else
#include <windows.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
#include <unistd.h>

#include <libproc.h>
#endif

namespace profile_probe
{
// Read cumulative process counters at phase boundaries, never on the hot path.
struct cost
{
    std::uint64_t cpu_ns{};
    std::uint64_t instructions{};

    static cost sample()
    {
        cost result;
#ifdef _WIN32
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
        {
            throw std::runtime_error("GetProcessTimes failed");
        }
        const auto ticks = [](FILETIME t) { return (std::uint64_t{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
        result.cpu_ns = (ticks(kernel) + ticks(user)) * 100;
#else
        rusage usage{};
        if (getrusage(RUSAGE_SELF, &usage) != 0)
        {
            throw std::runtime_error("getrusage failed");
        }
        const auto ns = [](timeval t)
        { return static_cast<std::uint64_t>(t.tv_sec) * 1'000'000'000 + static_cast<std::uint64_t>(t.tv_usec) * 1000; };
        result.cpu_ns = ns(usage.ru_utime) + ns(usage.ru_stime);
#endif
#if defined(__APPLE__) && defined(RUSAGE_INFO_V4)
        rusage_info_v4 info{};
        if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) == 0)
        {
            result.instructions = info.ri_instructions;
        }
#endif
        return result;
    }

    cost elapsed() const
    {
        const auto end = sample();
        if (end.cpu_ns < cpu_ns)
        {
            throw std::runtime_error("process CPU counter went backwards");
        }
        return {
            end.cpu_ns - cpu_ns,
            instructions && end.instructions > instructions ? end.instructions - instructions : 0
        };
    }

    friend std::ostream& operator<<(std::ostream& out, const cost& value)
    {
        return out << R"(,"cpu_ns":)" << value.cpu_ns << R"(,"instructions":)"
                   << (value.instructions ? std::to_string(value.instructions) : "null");
    }
};

// Sample the current process image. getrusage can include memory from the launcher before exec.
#if defined(__APPLE__) || defined(__linux__)
inline std::uint64_t resident_bytes(bool peak)
{
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count)
            == KERN_SUCCESS
        && count == MACH_TASK_BASIC_INFO_COUNT)
    {
        const auto bytes = peak ? info.resident_size_max : info.resident_size;
        if (bytes)
        {
            return bytes;
        }
    }
#else
    std::ifstream status("/proc/self/status");
    for (std::string field; status >> field;)
    {
        if (field == (peak ? "VmHWM:" : "VmRSS:"))
        {
            std::uint64_t kib{};
            std::string unit;
            if (status >> kib >> unit && kib && unit == "kB")
            {
                return kib * 1024;
            }
            break;
        }
        std::getline(status, field);
    }
#endif
    throw std::runtime_error("could not read resident memory");
}
#endif

// Finalize outside the timed phase. RSS is unavailable on some supported probe platforms.
struct latency_samples
{
    using clock = std::chrono::steady_clock;
    std::vector<std::int64_t> samples;

    void record(clock::time_point start)
    {
        samples.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start).count());
    }

    void report(std::size_t expected)
    {
        if (samples.size() != expected || samples.empty())
        {
            throw std::runtime_error("incomplete latency sample");
        }
        std::sort(samples.begin(), samples.end());
        std::cout << R"(,"p50_ns":)" << samples[(expected - 1) / 2] << R"(,"p99_ns":)"
                  << samples[(expected * 99 + 99) / 100 - 1];
#if defined(__APPLE__) || defined(__linux__)
        std::cout << R"(,"resident_bytes":)" << resident_bytes(false);
#else
        std::cout << R"(,"resident_bytes":null)";
#endif
    }
};

template <class Run>
int run(int argc, char** argv, Run measure)
{
    try
    {
        using profile = pace::resource_profile;
        for (auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
        {
            if (argc == 2 && argv[1] == pace::to_string(selected))
            {
                measure(selected);
                return 0;
            }
        }
        std::cerr << "expected one profile argument (throughput|low-memory|low-cpu|balanced)\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
} // namespace profile_probe
