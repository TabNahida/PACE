#pragma once

#include <pace/net/tcp.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>

#include <algorithm>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace pace::dns
{
struct bootstrap_addresses : std::enable_shared_from_this<bootstrap_addresses>
{
    using endpoints = std::vector<tcp::endpoint>;

    struct result
    {
        endpoints servers;
        std::exception_ptr failure;
    };

    using completion = channel<std::shared_ptr<const result>>;

    explicit bootstrap_addresses(std::function<endpoints()> lookup)
        : lookup_(std::move(lookup))
    {
    }

private:
    std::function<endpoints()> lookup_;
    std::mutex mutex_;
    std::shared_ptr<const result> cached_;
    deadline::clock::time_point expires_{};
    std::vector<std::weak_ptr<completion>> waiters_;
    bool pending_ = false;

    void launch()
    {
        std::thread(
            [self = shared_from_this(), value = std::make_shared<result>()]
            {
                try
                {
                    value->servers = self->lookup_();
                }
                catch (...)
                {
                    value->failure = std::current_exception();
                }
                std::vector<std::weak_ptr<completion>> listeners;
                {
                    const std::scoped_lock lock(self->mutex_);
                    if (!value->failure)
                    {
                        self->cached_ = value;
                        self->expires_ = deadline::clock::now() + std::chrono::minutes(1);
                    }
                    self->pending_ = false;
                    listeners.swap(self->waiters_);
                }
                for (const auto& listener : listeners)
                {
                    if (auto queue = listener.lock())
                    {
                        // Never full: each waiter owns a one-slot channel and is swapped out of waiters_ before
                        // its only send. A closed channel means the waiter gave up, which needs no answer.
                        (void)queue->try_send(value);
                    }
                }
            }
        ).detach();
    }

public:
    task<endpoints> get()
    {
        auto waiter = std::make_shared<completion>(this_context(), 1);
        {
            const std::scoped_lock lock(mutex_);
            if (cached_ && expires_ > deadline::clock::now())
            {
                co_return cached_->servers;
            }
            std::erase_if(waiters_, [](const auto& entry) { return entry.expired(); });
            waiters_.emplace_back(waiter);
            if (!pending_)
            {
                launch();
                pending_ = true;
            }
        }
        const auto answer = co_await waiter->receive();
        if (!answer)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if ((*answer)->failure)
        {
            std::rethrow_exception((*answer)->failure);
        }
        co_return (*answer)->servers;
    }
};

} // namespace pace::dns
