// Callback timers and timer awaiters.
#include "runtime/io_context_state.hpp"

namespace pace
{
io_context::timer_handle::~timer_handle()
{
    cancel();
}

io_context::timer_handle::timer_handle(timer_handle&& other) noexcept
    : timers_(std::move(other.timers_))
    , deadline_(other.deadline_)
    , id_(std::exchange(other.id_, 0))
{
}

io_context::timer_handle& io_context::timer_handle::operator=(timer_handle&& other) noexcept
{
    if (this != &other)
    {
        // A capture may rearm this handle when the old callback is released.
        timer_handle previous(std::move(*this));
        timers_ = std::move(other.timers_);
        deadline_ = other.deadline_;
        id_ = std::exchange(other.id_, 0);
    }
    return *this;
}

void io_context::timer_handle::cancel() noexcept
{
    const auto id = std::exchange(id_, 0);
    if (!id)
    {
        return;
    }
    auto timers = timers_.lock();
    timers_.reset();
    if (timers)
    {
        // Disarm before a capture can install another timer in this handle.
        auto node = timers->callbacks.extract({deadline_, id});
    }
}

io_context::timer_handle io_context::call_at(
    std::chrono::steady_clock::time_point deadline,
    unique_function<void()> callback
)
{
    if (impl_->running.load(std::memory_order_acquire))
    {
        check_affinity(this);
    }
    if (stopped())
    {
        throw std::system_error(cancelled());
    }
    if (!callback)
    {
        throw std::invalid_argument("empty timer callback");
    }
    if (!impl_->callbacks)
    {
        impl_->callbacks = std::make_shared<callback_timers>();
    }
    auto& timers = *impl_->callbacks;
    if (timers.next_id == UINT64_MAX)
    {
        throw std::overflow_error("timer identity exhausted");
    }
    ++timers.next_id;
    timer_handle handle;
    handle.deadline_ = deadline;
    handle.id_ = timers.next_id;
    handle.timers_ = impl_->callbacks;
    timers.callbacks.emplace(callback_timers::key{deadline, handle.id_}, std::move(callback));
    return handle;
}

bool io_context::timer_awaiter::await_ready() noexcept
{
    if (context.stopped())
    {
        error = cancelled();
        return true;
    }
    return false; // Even zero-duration sleeps yield, so they cannot starve shutdown.
}

void io_context::timer_awaiter::await_resume()
{
    if (token.can_be_cancelled())
    {
        registration.cancel();
        token.throw_if_cancelled();
    }
    if (error)
    {
        throw std::system_error(error.code());
    }
    if (context.stopped())
    {
        throw std::system_error(cancelled());
    }
}

bool io_context::arm(timer_awaiter& operation, std::coroutine_handle<> handle)
{
    check_affinity(this);
    if (stopped())
    {
        operation.error = cancelled();
        return false;
    }
    operation.continuation = handle;
    impl_->timers.push(&operation);
    return true;
}
} // namespace pace
