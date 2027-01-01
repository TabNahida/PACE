#pragma once

#include <pace/runtime/channel.hpp>
#include "gateway/drained.hpp"
#include "net/socket_ops.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ratio>
#include <vector>

namespace pace::tcp
{
// Only an unregistered socket may cross contexts. Keep the PROXY policy
// and its original deadline when handing off a fresh accept.
// Abandoning a queued accept must not touch either worker's poller.
struct accepted_socket
{
    explicit accepted_socket(stream&& socket) noexcept
        : value_(std::move(socket))
    {
    }

    accepted_socket(accepted_socket&&) noexcept = default;
    accepted_socket(const accepted_socket&) = delete;
    accepted_socket& operator=(const accepted_socket&) = delete;
    accepted_socket& operator=(accepted_socket&&) = delete;

    ~accepted_socket()
    {
        if (value_.fd_ != invalid_socket)
        {
            net::close_socket(std::exchange(value_.fd_, invalid_socket));
        }
    }

    stream take(io_context& io) && noexcept
    {
        value_.context_ = &io;
        return std::move(value_);
    }

    // Called on the owner after the HTTP session and its timers have gone
    // away. A prefetched receive could still hold bytes on the original ring.
    static bool detach_idle(stream& socket) noexcept
    {
#ifdef _WIN32
        (void)socket;
        return false;
#else
        if (!socket.is_open() || socket.context_ != io_context::current() || socket.reading_ || socket.writing_
            || socket.prefetch_reads_ || socket.pending_proxy_policy_ || socket.adopted_)
        {
            return false;
        }
        socket.context_->release_socket(socket.fd_);
        return true;
#endif
    }

private:
    stream value_;
};
} // namespace pace::tcp

namespace pace::gateway
{
// Windows keeps one exclusive listener per TCP endpoint. Distribute each
// accepted socket before its first operation can associate it with an IOCP.
inline std::size_t tcp_acceptor_count([[maybe_unused]] std::size_t workers) noexcept
{
#ifdef _WIN32
    return 1;
#else
    return workers;
#endif
}

struct keep_alive_position
{
    std::size_t served = 0;
    std::chrono::steady_clock::time_point idle_since{};
};

// Count distinct responding keep-alives once per period. Two responses
// in one period would undercount a busy worker as its round trip grows.
// Only connections active in successive periods may change owners.
class worker_activity
{
public:
    struct sample
    {
        std::uint32_t period = 0;
        bool seen = false;
    };

    explicit worker_activity(std::size_t workers)
        : load_(workers)
    {
    }

    bool enabled() const noexcept
    {
        return !load_.empty();
    }

    std::size_t choose(std::size_t local, sample& connection, std::chrono::steady_clock::time_point now)
    {
        using interval = std::chrono::duration<std::int64_t, std::ratio<1, 8>>;
        const auto period =
            static_cast<std::uint32_t>(std::chrono::duration_cast<interval>(now.time_since_epoch()).count());
        if (connection.seen && connection.period == period)
        {
            return local;
        }
        const bool repeating = connection.seen && period - connection.period == 1;
        connection = {period, true};
        auto& home = load_[local];
        if (home.period != period)
        {
            // Require a sustained gap. A short window during ramp-up or a
            // scheduling pause must not invite a wave of cross-worker moves.
            const auto last = period - home.period == 1 ? home.current : 0;
            home.floor = std::min(home.previous, last);
            const auto peak = std::max(home.previous, last);
            home.previous = last;
            home.current = 0;
            home.corrections = 0;
            home.period = period;
            home.publish(peak);
        }
        ++home.current;
        // A peer may cross the sampling boundary first and read this period's
        // report. Raise a stale low estimate during ramp-up before it could
        // invite transfers from a worker with the same number of active peers.
        if (behind(home.current, home.published))
        {
            home.publish(home.current);
        }
        // Ramp slowly after a change in load. Consider at most a quarter of
        // the hot connections and leave small differences alone.
        if (home.current % 4 != 0 || !repeating || home.floor < 4)
        {
            return local;
        }
        // Count workers close enough to our load to compete for a quiet
        // destination. Idle workers must not throttle a lone busy source.
        const auto comparable = home.floor - home.floor / 4;
        std::size_t sources = 1;
        auto target = local;
        auto least = home.floor;
        for (std::size_t i = 0; i < load_.size(); ++i)
        {
            const auto peer = (home.cursor + i) % load_.size();
            if (peer == local)
            {
                continue;
            }
            const auto value = load_[peer].report.load(std::memory_order_relaxed);
            const auto age = period - static_cast<std::uint32_t>(value >> 32);
            if (age == UINT32_MAX)
            {
                // The peer has already crossed the next sampling boundary.
                return local;
            }
            const auto recent = age <= 1 ? static_cast<std::uint32_t>(value) : 0;
            sources += recent >= comparable;
            if (recent < least)
            {
                least = recent;
                target = peer;
            }
        }
        if (!behind(home.floor, least))
        {
            return local;
        }
        // Several senders can see the same quiet worker until the next
        // report. Bound offers per period by the sustained gap. Spread
        // smaller corrections over more periods to avoid reversing them.
        // Small groups keep the original cadence unless many sources
        // could overwhelm one destination.
        if (home.floor > 32 || sources > 4)
        {
            const auto gap = home.floor - least;
            const bool large = gap > home.floor / 4;
            // A large gap excludes the target from the comparable set.
            const auto divisor = large ? std::max<std::size_t>(4, sources + 1) : load_.size();
            const auto share = large ? gap : gap / 4;
            const auto allowance = share / divisor;
            if (!allowance)
            {
                // Rotate a fractional allowance. Rounding up for every
                // sender could reverse the skew, rounding down stalls it.
                if (home.corrections || (local + std::uint64_t{period} * share) % load_.size() >= share)
                {
                    return local;
                }
            }
            else if (home.corrections >= allowance)
            {
                return local;
            }
            ++home.corrections;
        }
        home.cursor = target + 1;
        return target;
    }

private:
    static bool behind(std::uint32_t busy, std::uint32_t quiet) noexcept
    {
        // Keep the existing noise floor for small groups. With many
        // long-lived connections even a smaller share can persist.
        const auto threshold = std::min(std::max(2u, busy / 4), std::max(8u, busy / 16));
        return quiet < busy && busy - quiet > threshold;
    }

    struct alignas(128) worker
    {
        std::atomic<std::uint64_t> report{0};
        std::uint32_t period = 0, current = 0, previous = 0, floor = 0, published = 0, corrections = 0;
        std::size_t cursor = 0;

        void publish(std::uint32_t count) noexcept
        {
            published = count;
            report.store((std::uint64_t{period} << 32) | count, std::memory_order_relaxed);
        }
    };

    std::vector<worker> load_;
};

// One group per bound TCP endpoint. Only accepts, transfers and closes touch the counts.
// A queued socket keeps both its global cap slot and its worker reservation.
struct worker_balance
{
    struct delivery
    {
        tcp::accepted_socket socket;
        deadline expires;
        connection_slot slot;
        keep_alive_position position{};

        // try_send leaves this delivery intact on full or closed, so the acceptor can serve it locally.
        bool try_enqueue(channel<delivery>& queue)
        {
            const auto status = queue.try_send(std::move(*this));
            return status == send_status::sent || status == send_status::dropped_oldest;
        }
    };

    explicit worker_balance(std::size_t workers, bool rebalance = false)
        : active(workers)
        , activity(rebalance && workers > 1 ? workers : 0)
    {
        inbox.reserve(workers);
    }

    void add(io_context& io)
    {
        inbox.emplace_back(io, 64);
    }

    // On a local assignment (including fallback), the caller still owns
    // both the stream and its slot. Only a successful send transfers them.
    bool handoff(
        std::size_t local,
        tcp::stream& socket,
        deadline expires,
        connection_slot& slot,
        std::chrono::steady_clock::time_point accepted = {}
    )
    {
        const auto target = reserve(local, slot);
        if (target == local)
        {
            return false;
        }
        return enqueue(local, target, socket, expires, slot, {.idle_since = accepted});
    }

    bool move_idle(
        std::size_t local,
        std::size_t target,
        tcp::stream& socket,
        connection_slot& slot,
        keep_alive_position position
    )
    {
        if (target == local || !position.served || !tcp::accepted_socket::detach_idle(socket))
        {
            return false;
        }
        active[target].fetch_add(1, std::memory_order_relaxed);
        slot.assign(active[target]);
        return enqueue(local, target, socket, {}, slot, position);
    }

    // Destroy queued reservations before their counters.
    std::vector<std::atomic_size_t> active;
    std::vector<channel<delivery>> inbox;
    worker_activity activity;

private:
    bool enqueue(
        std::size_t local,
        std::size_t target,
        tcp::stream& socket,
        deadline expires,
        connection_slot& slot,
        keep_alive_position position
    )
    {
        delivery item{tcp::accepted_socket(std::move(socket)), expires, std::move(slot), position};
        if (item.try_enqueue(inbox[target]))
        {
            return true;
        }
        // A backlogged or draining peer must not stall this accept loop.
        active[local].fetch_add(1, std::memory_order_relaxed);
        item.slot.assign(active[local]);
        socket = std::move(item.socket).take(this_context());
        slot = std::move(item.slot);
        return false;
    }

    std::size_t reserve(std::size_t local, connection_slot& slot)
    {
        // Prefer local on ties. Retry when another accept took the same last
        // place during the scan. Concurrent closes may change the minimum.
        for (;;)
        {
            auto chosen = local;
            auto least = active[local].load(std::memory_order_relaxed);
            for (std::size_t i = 0; least && i < active.size(); ++i)
            {
                const auto load = active[i].load(std::memory_order_relaxed);
                if (load < least)
                {
                    chosen = i;
                    least = load;
                }
            }
            if (active[chosen].compare_exchange_strong(least, least + 1, std::memory_order_relaxed))
            {
                slot.assign(active[chosen]);
                return chosen;
            }
        }
    }
};

struct keep_alive_transfer
{
    worker_activity& activity;
    // This is the owner until requested() selects a different worker.
    // A failed handoff resets it before resuming the same connection.
    std::size_t target = 0;
    keep_alive_position position;
    worker_activity::sample sample{};

    bool requested(std::size_t served, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        const auto chosen = activity.choose(target, sample, now);
        if (chosen == target)
        {
            return false;
        }
        target = chosen;
        position = {served, now};
        return true;
    }
};
} // namespace pace::gateway
