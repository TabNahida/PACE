#pragma once

#include <pace/runtime/channel.hpp>
#include "gateway/drained.hpp"
#include "net/socket_ops.hpp"

#include <vector>

namespace pace::tcp
{
// Only a fresh accept, before the first operation registers the socket with
// a poller, may cross contexts. Keep the PROXY policy and its original deadline.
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

private:
    stream value_;
};
} // namespace pace::tcp

namespace pace::gateway
{
// One group per bound TCP endpoint. Only accepts and closes touch the counts.
// A queued socket keeps both its global cap slot and its worker reservation.
struct worker_balance
{
    struct delivery
    {
        tcp::accepted_socket socket;
        deadline expires;
        connection_slot slot;

        // try_send leaves this delivery intact on full or closed, so the acceptor can serve it locally.
        bool try_enqueue(channel<delivery>& queue)
        {
            const auto status = queue.try_send(std::move(*this));
            return status == send_status::sent || status == send_status::dropped_oldest;
        }
    };

    explicit worker_balance(std::size_t workers)
        : active(workers)
    {
        inbox.reserve(workers);
    }

    void add(io_context& io)
    {
        inbox.emplace_back(io, 64);
    }

    // On a local assignment (including fallback), the caller still owns
    // both the stream and its slot. Only a successful send transfers them.
    bool handoff(std::size_t local, tcp::stream& socket, deadline expires, connection_slot& slot)
    {
        const auto target = reserve(local, slot);
        if (target == local)
        {
            return false;
        }
        delivery item{tcp::accepted_socket(std::move(socket)), expires, std::move(slot)};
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

    // Destroy queued reservations before their counters.
    std::vector<std::atomic_size_t> active;
    std::vector<channel<delivery>> inbox;

private:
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
} // namespace pace::gateway
