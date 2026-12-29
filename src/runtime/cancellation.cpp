#include <pace/runtime/cancellation.hpp>
#include "runtime/reactor_allocator.hpp"

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace pace
{
struct cancellation_registration::implementation
{
    std::weak_ptr<detail::cancellation_state> owner;
    using entry = std::shared_ptr<implementation>;
    // While linked, this is the shared pointer that owns us (the head
    // or the preceding callback's next field). Protected by owner->mutex.
    entry* incoming = nullptr;
    entry next;
    unique_function<void()> callback;
    enum class phase
    {
        pending,
        running,
        done
    };
    std::atomic<phase> status{phase::pending};
    std::thread::id runner;

    void invoke() noexcept
    {
        // Only the winning cancellation request (or the constructor) can
        // invoke this entry. Publish its thread before a remover may read it.
        runner = std::this_thread::get_id();
        auto expected = phase::pending;
        if (!status.compare_exchange_strong(
                expected,
                phase::running,
                std::memory_order_release,
                std::memory_order_relaxed
            ))
        {
            return;
        }
        callback();
        status.store(phase::done, std::memory_order_release);
        status.notify_all();
    }

    void disable() noexcept
    {
        auto expected = phase::pending;
        if (!status.compare_exchange_strong(expected, phase::done, std::memory_order_acquire)
            && expected == phase::running && runner != std::this_thread::get_id())
        {
            status.wait(phase::running, std::memory_order_acquire);
        }
    }
};

struct detail::cancellation_state
{
    std::atomic<int> reason{0};
    pace::deadline expires;
    std::mutex mutex;
    using entry = cancellation_registration::implementation::entry;
    entry first;
    entry* tail = &first;
    std::vector<std::unique_ptr<cancellation_registration>> parents;

    explicit cancellation_state(pace::deadline when)
        : expires(when)
    {
    }

    // A long queue must never be destroyed recursively. Registrations may
    // also outlive their source or be released by another callback.
    static void clear(entry pending) noexcept
    {
        while (pending)
        {
            auto current = std::move(pending);
            pending = std::move(current->next);
        }
    }

    ~cancellation_state()
    {
        clear(std::move(first));
    }

    bool request(std::errc value) noexcept
    {
        int expected = 0;
        if (!reason.compare_exchange_strong(expected, static_cast<int>(value)))
        {
            return false;
        }
        entry pending;
        {
            std::scoped_lock lock(mutex);
            // Take every callback in one step. Unregistration will now use
            // disable() and cannot modify the detached chain.
            pending = std::move(first);
            tail = &first;
        }
        for (auto* node = pending.get(); node; node = node->next.get())
        {
            node->invoke();
        }
        clear(std::move(pending));
        return true;
    }
};

cancellation_registration::cancellation_registration(const cancellation_token& token, unique_function<void()> callback)
{
    if (!token.state_)
    {
        return;
    }
    impl_ = std::allocate_shared<implementation>(reactor_allocator<implementation>{});
    impl_->owner = token.state_;
    impl_->callback = std::move(callback);
    {
        std::scoped_lock lock(token.state_->mutex);
        if (!token.state_->reason.load())
        {
            impl_->incoming = token.state_->tail;
            *token.state_->tail = impl_;
            token.state_->tail = &impl_->next;
            return;
        }
    }
    impl_->invoke(); // An already-cancelled source notifies before registration returns.
}

cancellation_registration::~cancellation_registration()
{
    if (!impl_)
    {
        return;
    }
    if (auto state = impl_->owner.lock())
    {
        std::scoped_lock lock(state->mutex);
        // Cancellation takes the whole queue and never accepts another
        // entry. A constructor racing the request may run inline without
        // ever acquiring a link, even while older entries remain queued.
        if (state->first && impl_->incoming)
        {
            auto* link = impl_->incoming;
            *link = std::move(impl_->next);
            if (*link)
            {
                (*link)->incoming = link;
            }
            else
            {
                state->tail = link;
            }
            // No notifier can have taken this entry while it was still linked.
            return;
        }
    }
    impl_->disable();
}
} // namespace pace

namespace pace
{
std::error_code cancellation_token::error() const noexcept
{
    if (!state_)
    {
        return {};
    }
    if (auto reason = state_->reason.load())
    {
        return std::make_error_code(static_cast<std::errc>(reason));
    }
    return state_->expires.expired() ? std::make_error_code(std::errc::timed_out) : std::error_code{};
}

void cancellation_token::throw_if_error() const
{
    if (auto e = error())
    {
        throw std::system_error(e);
    }
}

deadline cancellation_token::expires() const noexcept
{
    return state_ ? state_->expires : deadline{};
}

cancellation_source::cancellation_source()
    : cancellation_source(pace::deadline{})
{
}

cancellation_source::cancellation_source(pace::deadline expires)
    : state_(std::allocate_shared<detail::cancellation_state>(reactor_allocator<detail::cancellation_state>{}, expires))
{
}

bool cancellation_source::request_cancellation() const noexcept
{
    return state_->request(std::errc::operation_canceled);
}

bool cancellation_source::request_timeout() const noexcept
{
    return state_->request(std::errc::timed_out);
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): public API; the by-value signature is kept for ABI stability
void cancellation_source::link(cancellation_token parent)
{
    if (!parent.can_be_cancelled())
    {
        return;
    }
    if (parent.state_ == state_)
    {
        throw std::invalid_argument("cannot link a cancellation source to itself");
    }
    std::weak_ptr<detail::cancellation_state> child = state_;
    auto forward = [child, parent = std::weak_ptr<detail::cancellation_state>(parent.state_)]
    {
        auto owner = parent.lock();
        if (auto state = child.lock())
        {
            state->request(
                owner && cancellation_token(owner).error() == std::errc::timed_out ? std::errc::timed_out
                                                                                   : std::errc::operation_canceled
            );
        }
    };
    state_->parents.push_back(std::make_unique<cancellation_registration>(parent, std::move(forward)));
    if (auto error = parent.error())
    {
        state_->request(error == std::errc::timed_out ? std::errc::timed_out : std::errc::operation_canceled);
    }
}
} // namespace pace
