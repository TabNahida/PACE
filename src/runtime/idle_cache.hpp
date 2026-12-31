#pragma once

#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <utility>

namespace pace::detail
{
// Intrusive, reactor-thread-only registration. A cache may outlive run().
// Its sweep must only release unused storage and returns true to stay registered.
class idle_cache
{
public:
    idle_cache(const idle_cache&) = delete;
    idle_cache& operator=(const idle_cache&) = delete;

protected:
    using sweep = bool (*)(idle_cache&) noexcept;

    explicit idle_cache(sweep action) noexcept
        : action_(action)
    {
    }

    ~idle_cache()
    {
        detach();
    }

    void watch() noexcept;

private:
    friend class cache_maintenance;
    idle_cache** previous_{};
    idle_cache* next_{};
    sweep action_;

    void detach() noexcept
    {
        if (previous_)
        {
            *previous_ = next_;
            if (next_)
            {
                next_->previous_ = previous_;
            }
            previous_ = nullptr;
            next_ = nullptr;
        }
    }
};

// One deadline for the whole worker. A busy worker samples the clock only
// occasionally, while a sleeping worker wakes until its caches are drained.
class cache_maintenance
{
public:
    using clock = std::chrono::steady_clock;

    explicit cache_maintenance(std::chrono::milliseconds period) noexcept
        : parent_(std::exchange(active_worker, this))
        , period_(period)
    {
    }

    cache_maintenance(const cache_maintenance&) = delete;
    cache_maintenance& operator=(const cache_maintenance&) = delete;

    ~cache_maintenance()
    {
        active_worker = parent_;
        for (auto** head : {&pending_, &checking_})
        {
            while (*head)
            {
                (*head)->detach();
            }
        }
    }

    void set_idle_reclaimer(void (*reclaim)() noexcept) noexcept
    {
        reclaim_ = reclaim;
        reclaim_pending_ = false;
    }

    [[nodiscard]] int poll_timeout(int timeout) noexcept
    {
        return poll_timeout(timeout, []() noexcept { return true; });
    }

    template <class CanReclaim>
    [[nodiscard]] int poll_timeout(int timeout, CanReclaim can_reclaim) noexcept
    {
        timeout = inspect(timeout);
        if (timeout && reclaim_pending_)
        {
            // A remote post may have arrived since this turn drained the inbox.
            // Leave the notification pending until the worker can really wait.
            if (can_reclaim())
            {
                reclaim_pending_ = false;
                reclaim_();
            }
            // Recheck the inbox, timers and ready work before blocking.
            return 0;
        }
        return timeout;
    }

private:
    friend class idle_cache;
    static inline constinit thread_local cache_maintenance* active_worker = nullptr;
    cache_maintenance* parent_;
    idle_cache* pending_{};
    idle_cache* checking_{};
    clock::time_point deadline_{};
    std::chrono::milliseconds period_;
    unsigned turns_{};
    bool reclaim_pending_{};
    void (*reclaim_)() noexcept = nullptr;

    int inspect(int timeout) noexcept
    {
        if (empty() || (!timeout && (++turns_ & 63U)))
        {
            return timeout;
        }
        const auto now = clock::now();
        if (now >= deadline_)
        {
            advance(now);
            if (empty())
            {
                // A busy turn can finish the sweep before it is safe to reclaim.
                reclaim_pending_ = reclaim_ != nullptr;
                return timeout;
            }
        }
        if (!timeout)
        {
            return 0;
        }
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(deadline_ - now).count();
        return timeout < 0 || delay < timeout ? static_cast<int>(delay) : timeout;
    }

    bool empty() const noexcept
    {
        return !pending_ && !checking_;
    }

    void enqueue(idle_cache& entry) noexcept
    {
        if (pending_)
        {
            pending_->previous_ = &entry.next_;
        }
        entry.next_ = pending_;
        entry.previous_ = &pending_;
        pending_ = &entry;
    }

    void advance(clock::time_point now) noexcept
    {
        if (!checking_)
        {
            checking_ = std::exchange(pending_, nullptr);
            checking_->previous_ = &checking_;
        }
        // Spread coincident expirations over multiple I/O turns. Newly
        // registered or renewed caches wait for the next generation.
        for (std::size_t n = 0; checking_ && n < 32; ++n)
        {
            auto& entry = *checking_;
            entry.detach();
            if (entry.action_(entry))
            {
                enqueue(entry);
            }
        }
        deadline_ = now + (checking_ ? std::chrono::milliseconds{1} : period_);
    }
};

inline void idle_cache::watch() noexcept
{
    if (!previous_)
    {
        if (auto* owner = cache_maintenance::active_worker)
        {
            if (owner->empty())
            {
                owner->reclaim_pending_ = false;
                owner->deadline_ = cache_maintenance::clock::now() + owner->period_;
            }
            owner->enqueue(*this);
        }
    }
}
} // namespace pace::detail
