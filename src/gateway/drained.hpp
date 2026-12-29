#pragma once

#include <pace/gateway/edge.hpp>
#include "http/drain.hpp"

#include <atomic>
#include <cstddef>
#include <utility>

namespace pace::gateway
{
// The connections of one http::app listener that are open, counted across its workers, and their limit.
struct connection_cap
{
    std::atomic<std::size_t> open{0};
    std::size_t limit = 0;
    http::detail::connection_counts* counts = nullptr;
};

// One place under a connection_cap, given back on destruction. A connection's task takes it as a parameter, so
// the coroutine frame owns it from its creation: the place is returned however the task ends, including a task
// that is destroyed before it starts.
class connection_slot
{
public:
    connection_slot() = default;

    /// Takes a place if `cap` has one left; test the result.
    explicit connection_slot(connection_cap& cap) noexcept
    {
        if (!cap.limit || cap.open.fetch_add(1, std::memory_order_relaxed) < cap.limit)
        {
            cap_ = &cap;
            if (cap.counts)
            {
                cap.counts->accepted.fetch_add(1, std::memory_order_relaxed);
                cap.counts->active.fetch_add(1, std::memory_order_relaxed);
            }
        }
        else
        {
            cap.open.fetch_sub(1, std::memory_order_relaxed);
            if (cap.counts)
            {
                cap.counts->rejected.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    connection_slot(connection_slot&& other) noexcept
        : cap_(std::exchange(other.cap_, nullptr))
        , load_(std::exchange(other.load_, nullptr))
    {
    }

    connection_slot& operator=(connection_slot&& other) noexcept
    {
        if (this != &other)
        {
            release();
            cap_ = std::exchange(other.cap_, nullptr);
            load_ = std::exchange(other.load_, nullptr);
        }
        return *this;
    }

    connection_slot(const connection_slot&) = delete;
    connection_slot& operator=(const connection_slot&) = delete;

    ~connection_slot()
    {
        release();
    }

    explicit operator bool() const noexcept
    {
        return cap_ != nullptr;
    }

private:
    friend struct worker_balance;

    // The worker reservation includes connections waiting for delivery.
    void assign(std::atomic_size_t& reserved) noexcept
    {
        if (load_)
        {
            load_->fetch_sub(1, std::memory_order_relaxed);
        }
        load_ = &reserved;
    }

    void release() noexcept
    {
        if (auto* load = std::exchange(load_, nullptr))
        {
            load->fetch_sub(1, std::memory_order_relaxed);
        }
        if (auto* cap = std::exchange(cap_, nullptr))
        {
            if (cap->limit)
            {
                cap->open.fetch_sub(1, std::memory_order_relaxed);
            }
            if (cap->counts)
            {
                cap->counts->active.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    }

    connection_cap* cap_ = nullptr;
    std::atomic_size_t* load_ = nullptr;
};

struct worker_balance;

// serve_gateway that stops gracefully on `drain` (http::app): the listener closes, so new connections are refused,
// and the accepted connections finish as drain_signal describes. Returns once they have all ended. `drain` belongs
// to the listener's context and outlives the task. A connection accepted while `cap`, when set, is at its limit is
// closed at once; `cap` outlives the task. A worker without a listener receives its connections exclusively from
// the balance inbox for this endpoint.
task<void> serve_gateway_drained(
    tcp::listener* listener,
    http::handler handle,
    gateway_options options,
    http::drain_signal& drain,
    connection_cap* cap = nullptr,
    worker_balance* balance = nullptr,
    std::size_t worker = 0
);
} // namespace pace::gateway
