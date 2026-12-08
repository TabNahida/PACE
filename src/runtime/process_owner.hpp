#pragma once

// Internal: tells the process that created a poller from a fork child that inherited it.
#include <atomic>
#include <cstdint>

#include <pthread.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

namespace pace
{
#ifndef MADV_WIPEONFORK
// Counts the forks this process image has been through. The child handler of pthread_atfork bumps it, so a check is
// one load instead of a getpid() system call (FreeBSD has no cached process ID).
inline std::atomic<std::uint64_t>& fork_generation() noexcept
{
    static std::atomic<std::uint64_t> generation{0};
    static const int registered =
        ::pthread_atfork(nullptr, nullptr, [] { generation.fetch_add(1, std::memory_order_relaxed); });
    static_cast<void>(registered);
    return generation;
}
#endif

// On Linux a private byte is zeroed by the kernel in every fork child, including before child atfork handlers run,
// so the check is a memory read. A poller created in that child gets its own byte. When the page cannot be set up
// the check compares process IDs. Systems without such pages compare a fork count kept by pthread_atfork.
class process_owner
{
#ifdef MADV_WIPEONFORK
    const pid_t process_ = ::getpid();
    unsigned char* marker_ = nullptr;
#else
    const std::uint64_t generation_ = fork_generation().load(std::memory_order_relaxed);
#endif

public:
    process_owner() noexcept
    {
#ifdef MADV_WIPEONFORK
        auto* page = ::mmap(nullptr, 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page != MAP_FAILED)
        {
            if (::madvise(page, 1, MADV_WIPEONFORK) == 0)
            {
                marker_ = static_cast<unsigned char*>(page);
                *marker_ = 1;
            }
            else
            {
                ::munmap(page, 1);
            }
        }
#endif
    }

    process_owner(const process_owner&) = delete;
    process_owner& operator=(const process_owner&) = delete;

    ~process_owner()
    {
#ifdef MADV_WIPEONFORK
        if (marker_)
        {
            ::munmap(marker_, 1);
        }
#endif
    }

    [[nodiscard]] bool current() const noexcept
    {
#ifdef MADV_WIPEONFORK
        // The kernel changes this byte without a C++ store.
        return marker_ ? *static_cast<const volatile unsigned char*>(marker_) != 0 : ::getpid() == process_;
#else
        return fork_generation().load(std::memory_order_relaxed) == generation_;
#endif
    }
};
} // namespace pace
