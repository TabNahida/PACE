#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>
#include <vector>

namespace pace::http
{
namespace detail
{
// The app owns these counters across all its worker contexts and drains.
struct connection_counts
{
    std::atomic<std::uint64_t> active{}, accepted{}, rejected{};
    std::atomic<std::uint64_t> quic_active{}, quic_accepted{}, quic_accept_errors{};
    std::atomic<std::uint64_t> http1_errors{}, http2_errors{}, http3_errors{}, tls_failures{};
};
} // namespace detail

// A graceful-stop request shared by the listeners and connections of one context (http::app). Listeners stop
// accepting, HTTP/1 closes idle connections and answers the request in flight with Connection: close, HTTP/2 and
// HTTP/3 send GOAWAY and finish their open streams. Use on the owning context only.
class drain_signal
{
public:
    // Unsubscribes when destroyed. A subscription must not outlive its signal.
    class subscription
    {
    public:
        subscription() = default;

        subscription(drain_signal& signal, std::uint64_t id) noexcept
            : signal_(&signal)
            , id_(id)
        {
        }

        subscription(subscription&& other) noexcept
            : signal_(std::exchange(other.signal_, nullptr))
            , id_(other.id_)
        {
        }

        subscription& operator=(subscription&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                signal_ = std::exchange(other.signal_, nullptr);
                id_ = other.id_;
            }
            return *this;
        }

        subscription(const subscription&) = delete;
        subscription& operator=(const subscription&) = delete;

        ~subscription()
        {
            reset();
        }

        void reset() noexcept
        {
            if (auto* signal = std::exchange(signal_, nullptr))
            {
                signal->callbacks_.erase(id_);
            }
        }

    private:
        drain_signal* signal_ = nullptr;
        std::uint64_t id_ = 0;
    };

    detail::connection_counts* counts = nullptr;

    drain_signal() = default;
    drain_signal(const drain_signal&) = delete;
    drain_signal& operator=(const drain_signal&) = delete;
    ~drain_signal() = default;

    [[nodiscard]] bool requested() const noexcept
    {
        return requested_;
    }

    // Runs every callback subscribed now, once. Callbacks may subscribe or unsubscribe.
    void request()
    {
        if (std::exchange(requested_, true))
        {
            return;
        }
        std::vector<std::uint64_t> ids;
        ids.reserve(callbacks_.size());
        for (const auto& entry : callbacks_)
        {
            ids.push_back(entry.first);
        }
        for (const auto id : ids)
        {
            if (auto found = callbacks_.find(id); found != callbacks_.end())
            {
                auto callback = found->second;
                callback();
            }
        }
    }

    // `callback` runs when request() is called later; it is not run for a request already made.
    [[nodiscard]] subscription subscribe(std::function<void()> callback)
    {
        const auto id = next_++;
        callbacks_.emplace(id, std::move(callback));
        return {*this, id};
    }

private:
    std::map<std::uint64_t, std::function<void()>> callbacks_;
    std::uint64_t next_ = 1;
    bool requested_ = false;
};
} // namespace pace::http
