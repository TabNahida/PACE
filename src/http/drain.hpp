#pragma once

#include <pace/gateway/observer.hpp>

#include <utility>

namespace pace::http
{
namespace detail
{
using connection_counts = gateway::connection_counts;
} // namespace detail

// A graceful-stop request shared by the listeners and connections of one context (http::app). Listeners stop
// accepting, HTTP/1 closes idle connections and answers the request in flight with Connection: close, HTTP/2 and
// HTTP/3 send GOAWAY and finish their open streams. Use on the owning context only.
class drain_signal
{
    // Each subscriber lives in its owning coroutine. Keeping the links there
    // makes both connection setup and removal constant time, with no ID map.
    struct link
    {
        link* previous = this;
        link* next = this;
        void (*notify)(link*) = nullptr;

        void unlink() noexcept
        {
            previous->next = next;
            next->previous = previous;
            previous = next = this;
        }
    };

public:
    // The signal must outlive its subscriptions. An absent or already
    // requested signal leaves the subscription unlinked.
    template <class Callback>
    class subscription final : private link
    {
    public:
        subscription(drain_signal* signal, Callback callback)
            : callback_(std::move(callback))
        {
            if (signal && !signal->requested_)
            {
                this->notify = [](link* item)
                {
                    // The callback may destroy its own subscription.
                    auto call = std::move(static_cast<subscription*>(item)->callback_);
                    call();
                };
                this->next = &signal->callbacks_;
                this->previous = this->next->previous;
                this->previous->next = this;
                this->next->previous = this;
            }
        }

        subscription(const subscription&) = delete;
        subscription& operator=(const subscription&) = delete;

        ~subscription()
        {
            this->unlink();
        }

    private:
        Callback callback_;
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
        // Unlink before invoking. The next subscriber may disappear, and a
        // callback added during shutdown must not join this traversal.
        while (callbacks_.next != &callbacks_)
        {
            auto* item = callbacks_.next;
            item->unlink();
            item->notify(item);
        }
    }

    template <class Callback>
    [[nodiscard]] auto subscribe(Callback callback)
    {
        return subscription<Callback>(this, std::move(callback));
    }

private:
    link callbacks_;
    bool requested_ = false;
};
} // namespace pace::http
