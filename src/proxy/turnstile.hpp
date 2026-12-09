#pragma once

#include <pace/runtime/channel.hpp>

#include <algorithm>
#include <deque>
#include <memory>

namespace pace::proxy::detail
{
// An asynchronous lock that admits its waiters in arrival order, any number of them. A waiter cancelled while it
// waits leaves the queue, and one cancelled after the lock was handed to it passes the lock on.
class turnstile
{
    struct waiter
    {
        channel<int> ready;
        bool granted = false;

        explicit waiter(io_context& io)
            : ready(io, 1)
        {
        }
    };

public:
    explicit turnstile(io_context& io)
        : io_(&io)
    {
    }

    // Held until destroyed.
    class [[nodiscard]] hold
    {
    public:
        explicit hold(turnstile* owner) noexcept
            : owner_(owner)
        {
        }

        hold(hold&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
        {
        }

        hold& operator=(hold&&) = delete;
        hold(const hold&) = delete;
        hold& operator=(const hold&) = delete;

        ~hold()
        {
            if (owner_)
            {
                owner_->release();
            }
        }

    private:
        turnstile* owner_;
    };

    task<hold> acquire()
    {
        if (!busy_)
        {
            busy_ = true;
            co_return hold(this);
        }
        auto entry = std::make_shared<waiter>(*io_);
        waiting_.push_back(entry);

        // Leaves the queue, or passes on a lock it was handed, if the wait ends without taking it.
        struct abandon
        {
            turnstile& owner;
            const std::shared_ptr<waiter>& entry;
            bool taken = false;

            abandon(turnstile& lock, const std::shared_ptr<waiter>& self)
                : owner(lock)
                , entry(self)
            {
            }

            abandon(const abandon&) = delete;
            abandon& operator=(const abandon&) = delete;

            ~abandon()
            {
                if (taken)
                {
                    return;
                }
                if (entry->granted)
                {
                    owner.release();
                }
                else
                {
                    std::erase(owner.waiting_, entry);
                }
            }
        } guard{*this, entry};

        (void)co_await entry->ready.receive();
        guard.taken = true;
        co_return hold(this);
    }

private:
    void release() noexcept
    {
        if (waiting_.empty())
        {
            busy_ = false;
            return;
        }
        auto next = std::move(waiting_.front());
        waiting_.pop_front();
        next->granted = true;
        (void)next->ready.try_send(1);
    }

    io_context* io_;
    bool busy_ = false;
    std::deque<std::shared_ptr<waiter>> waiting_;
};
} // namespace pace::proxy::detail
