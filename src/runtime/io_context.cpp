#include "runtime/frame_pool.hpp"
#include "runtime/idle_cache.hpp"
#include "runtime/io_context_state.hpp"

#include <array>
#include <bit>
#include <cstdio>
#include <new>

namespace pace
{
namespace
{
constexpr std::size_t smallest_frame = 32;
constexpr std::size_t largest_frame = 4096;

constexpr std::size_t frame_class(std::size_t size) noexcept
{
    if (size <= smallest_frame)
    {
        return 0;
    }
    // Split each doubling into quarters. The next two bits after the
    // leading one select a quarter. Subtract one to round up at boundaries.
    const auto order = std::bit_width(size - 1) - 1;
    const auto quarter = ((size - 1) >> (order - 2)) & 3;
    const auto group = static_cast<std::size_t>(order - std::countr_zero(smallest_frame));
    return 4 * group + quarter + 1;
}

constexpr std::size_t frame_capacity(std::size_t index) noexcept
{
    const auto base = smallest_frame << (index / 4);
    return base + (index % 4) * (base / 4);
}

// Allocations and sized deallocations can run on different reactors.
static_assert(
    []
    {
        for (std::size_t index = 0; index <= frame_class(largest_frame); ++index)
        {
            const auto size = frame_capacity(index);
            if (frame_class(size) != index || frame_class(size + 1) != index + 1)
            {
                return false;
            }
        }
        return true;
    }()
);

struct frame_cache : detail::idle_cache
{
    using idle_cache::watch;
    detail::cache_maintenance maintenance;

    struct node
    {
        node* next;
        bool cold;
    };

    std::array<node*, frame_class(largest_frame) + 1> lists{};
    std::size_t retained = 0;
    const std::size_t limit;

    explicit frame_cache(const detail::resource_limits& limits) noexcept
        : idle_cache(trim)
        , maintenance(limits.cache_interval)
        , limit(limits.frame_cache_bytes)
    {
    }

    frame_cache(const frame_cache&) = delete;
    frame_cache& operator=(const frame_cache&) = delete;

    // Recently returned storage is at the front of each size class.
    // A block has to survive a complete period without reuse to be cold.
    static bool trim(idle_cache& entry) noexcept
    {
        auto& cache = static_cast<frame_cache&>(entry);
        std::size_t releases = 0;
        for (std::size_t i = 0; i < cache.lists.size(); ++i)
        {
            auto** slot = &cache.lists[i];
            while (*slot && !(*slot)->cold)
            {
                (*slot)->cold = true;
                slot = &(*slot)->next;
            }
            while (*slot)
            {
                auto* old = *slot;
                *slot = old->next;
                cache.retained -= frame_capacity(i);
                ::operator delete(old);
                if (++releases == 512)
                {
                    return cache.retained != 0;
                }
            }
        }
        return cache.retained != 0;
    }

    ~frame_cache()
    {
        for (auto* head : lists)
        {
            while (head)
            {
                auto* next = head->next;
                ::operator delete(head);
                head = next;
            }
        }
    }
};

constinit thread_local frame_cache* active_frame_cache = nullptr;
} // namespace

std::size_t detail::retained_frame_bytes() noexcept
{
    return active_frame_cache ? active_frame_cache->retained : 0;
}

std::size_t detail::inbox_wake_count(io_context& io)
{
    std::scoped_lock lock(io.impl_->inbox_mutex);
    return io.impl_->inbox_wakes;
}

void* detail::promise_base::operator new(std::size_t size)
{
    if (frame_pool_enabled && size <= largest_frame)
    {
        const auto index = frame_class(size);
        const auto capacity = frame_capacity(index);
        if (auto* cache = active_frame_cache; cache && cache->lists[index])
        {
            auto* head = cache->lists[index];
            cache->lists[index] = head->next;
            cache->retained -= capacity;
            return head;
        }
        // A task can be allocated off-reactor and destroyed by a reactor.
        return ::operator new(capacity);
    }
    return ::operator new(size);
}

void* detail::promise_base::operator new(std::size_t size, std::align_val_t alignment)
{
    if (alignment <= std::align_val_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__})
    {
        return operator new(size);
    }
    return ::operator new(size, alignment);
}

void detail::promise_base::operator delete(void* frame, std::size_t size) noexcept
{
    if (auto* cache = active_frame_cache; frame_pool_enabled && cache && size <= largest_frame)
    {
        const auto index = frame_class(size);
        const auto capacity = frame_capacity(index);
        if (cache->retained + capacity <= cache->limit)
        {
            cache->watch();
            cache->lists[index] = ::new (frame) frame_cache::node{cache->lists[index], false};
            cache->retained += capacity;
            return;
        }
    }
    ::operator delete(frame);
}

void detail::promise_base::operator delete(void* frame, std::size_t size, std::align_val_t alignment) noexcept
{
    if (alignment <= std::align_val_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__})
    {
        operator delete(frame, size);
    }
    else
    {
        ::operator delete(frame, alignment);
    }
}

constinit thread_local io_context* active_context = nullptr;
constinit thread_local const void* active_service_key = nullptr;
constinit thread_local void* active_service_value = nullptr;

void throw_foreign_affinity()
{
    throw std::logic_error("I/O must execute on its owning io_context");
}

resource_profile default_resource_profile() noexcept
{
#if defined(PACE_DEFAULT_LOW_MEMORY)
    return resource_profile::low_memory;
#elif defined(PACE_DEFAULT_LOW_CPU)
    return resource_profile::low_cpu;
#elif defined(PACE_DEFAULT_BALANCED)
    return resource_profile::balanced;
#else
    return resource_profile::throughput;
#endif
}

io_context::io_context(io_backend selected)
    : io_context(selected, default_resource_profile())
{
}

io_context::io_context(io_backend selected, resource_profile profile)
    : impl_(std::make_unique<implementation>(selected, profile))
{
    completion_io_ = impl_->completion_io;
    impl_->anchor->context = this;
}

io_backend io_context::backend() const noexcept
{
    return impl_->poller.backend();
}

resource_profile io_context::profile() const noexcept
{
    return impl_->profile;
}

void io_context::set_idle_reclaimer(void (*reclaim)() noexcept)
{
    if (current() != this)
    {
        throw std::logic_error("idle reclamation requires the running context");
    }
    active_frame_cache->maintenance.set_idle_reclaimer(reclaim);
}

io_context::~io_context()
{
    // Caller must join run() before destruction. Destruct user objects while the
    // entire implementation is alive, and reject reentrant submissions.
    stop();
    {
        // From here on remote_access::post refuses work; one already inside it finishes first.
        std::scoped_lock lock(impl_->anchor->mutex);
        impl_->anchor->context = nullptr;
    }
    impl_->drain_sockets();
    impl_->cancel_all(false);
    if (impl_->retain_requests)
    {
        // A terminal completion may have been lost. Keep the frames, services and
        // backend-owned buffers at their original addresses until process exit.
        try
        {
            std::rethrow_exception(impl_->first_error);
        }
        catch (const std::exception& error)
        {
            std::fprintf(stderr, "PACE: retaining pending I/O requests: %s\n", error.what());
        }
        catch (...)
        {
            std::fputs("PACE: retaining pending I/O requests after a completion drain failure\n", stderr);
        }
        impl_->cancellations.reset();
        [[maybe_unused]] auto* retained = impl_.release();
        return;
    }
    impl_->incoming_tasks.clear();
    impl_->incoming_posts.clear();
    impl_->posts.clear();
    for (auto root : impl_->roots)
    {
        root.destroy();
    }
    impl_->roots.clear();
    impl_->ready.clear();
    impl_->services.clear();
}

io_context* io_context::current() noexcept
{
    return active_context;
}

void io_context::stop() noexcept
{
    if (!stopping_.exchange(true, std::memory_order_acq_rel))
    {
        impl_->poller.wake();
    }
}

std::shared_ptr<void> io_context::local_state(
    std::shared_ptr<const void> key,
    unique_function<std::shared_ptr<void>()> create
)
{
    check_affinity(this);
    if (!key || !create)
    {
        throw std::invalid_argument("invalid context service");
    }
    if (stopped())
    {
        throw std::system_error(cancelled());
    }
    auto it = impl_->services.find(key.get());
    if (it != impl_->services.end())
    {
        return it->second.value;
    }
    auto value = create();
    if (!value)
    {
        throw std::invalid_argument("empty context service");
    }
    const auto* const address = key.get();
    impl_->services.emplace(address, implementation::service{std::move(key), value});
    return value;
}

void* io_context::find_local_state(const void* key)
{
    check_affinity(this);
    if (stopped())
    {
        throw std::system_error(cancelled());
    }
    if (active_service_key == key)
    {
        return active_service_value;
    }
    const auto it = impl_->services.find(key);
    if (it == impl_->services.end())
    {
        return nullptr;
    }
    active_service_key = key;
    active_service_value = it->second.value.get();
    return active_service_value;
}

void io_context::spawn(task<void> work)
{
    auto& p = *impl_;
    if (current() == this)
    {
        if (stopped())
        {
            throw std::system_error(cancelled());
        }
        p.adopt_root(*this, work);
        return;
    }
    bool notify;
    {
        std::scoped_lock lock(p.inbox_mutex);
        if (stopped())
        {
            throw std::system_error(cancelled());
        }
        p.incoming_tasks.push_back(std::move(work));
        notify = p.mark_inbox();
    }
    if (notify)
    {
        p.poller.wake();
    }
}

void scheduler_access::start_inline(io_context& io, task<void> work)
{
    if (io_context::current() != &io)
    {
        throw std::logic_error("inline dispatch requires the running context");
    }
    if (io.stopped())
    {
        throw std::system_error(cancelled());
    }
    io.impl_->adopt_root(io, work, true);
}

void io_context::post(unique_function<void()> work)
{
    if (!work)
    {
        throw std::invalid_argument("empty posted function");
    }
    auto& p = *impl_;
    if (current() == this)
    {
        if (stopped())
        {
            throw std::system_error(cancelled());
        }
        p.posts.push_back(std::move(work));
        return;
    }
    bool notify;
    {
        std::scoped_lock lock(p.inbox_mutex);
        if (stopped())
        {
            throw std::system_error(cancelled());
        }
        p.incoming_posts.push_back(std::move(work));
        notify = p.mark_inbox();
    }
    if (notify)
    {
        p.poller.wake();
    }
}

void task<void>::promise_type::complete_root() noexcept
{
    // A root has no awaiting parent. Reuse its continuation until the reactor reaps it.
    auto& p = *root_context->impl_;
    continuation = p.completed_head;
    p.completed_head = handle_type::from_promise(*this);
}

void io_context::schedule(std::coroutine_handle<> handle, bool yielded)
{
    check_affinity(this);
    impl_->ready.push_back(handle);
    impl_->poll_after_yield |= yielded;
}

void io_context::yield_awaiter::await_resume()
{
    token.throw_if_cancelled();
    if (context.stopped())
    {
        throw std::system_error(cancelled());
    }
}

void io_context::run()
{
    auto& p = *impl_;
    if (active_context)
    {
        throw std::logic_error("nested io_context::run is not supported");
    }
    p.poller.check_process();
    if (p.running.exchange(true))
    {
        throw std::logic_error("io_context already running");
    }

    frame_cache frames(p.limits);

    struct reset_guard
    {
        implementation& p;

        explicit reset_guard(implementation& owner) noexcept
            : p(owner)
        {
        }

        reset_guard(const reset_guard&) = delete;
        reset_guard& operator=(const reset_guard&) = delete;

        ~reset_guard()
        {
            active_frame_cache = nullptr;
            active_service_key = nullptr;
            active_service_value = nullptr;
            active_context = nullptr;
            p.running.store(false);
        }
    } guard{p};

    if (p.has_run)
    {
        throw std::logic_error("io_context is single-use");
    }
    p.has_run = true;
    active_frame_cache = &frames;
    active_context = this;
    try
    {
        run_loop();
    }
    catch (...)
    {
        if (!p.first_error)
        {
            p.first_error = std::current_exception();
        }
        stop();
    }
    p.drain_sockets();
    if (p.first_error)
    {
        if (!p.cancellation_started)
        {
            p.cancel_all(false);
        }
        std::rethrow_exception(p.first_error);
    }
}

void io_context::implementation::drain_sockets() noexcept
{
    if (retain_requests || socket_operations.empty())
    {
        return;
    }
    poller.start_drain();
    socket_operations.for_each([](socket_io& operation) { operation.cancel(cancelled()); });
    std::array<poll_event, 256> events{};
    try
    {
        while (!socket_operations.empty())
        {
            poller.wait(events, -1);
        }
    }
    catch (...)
    {
        first_error = std::current_exception();
        retain_requests = !socket_operations.empty();
    }
}

void io_context::run_loop()
{
    auto& p = *impl_;
    profiling::scope run_timing(profiling::stage::reactor_run);
    auto& caches = active_frame_cache->maintenance;
    // By value on purpose: taking the exception_ptr by reference changes how this loop is compiled and
    // made the yield hot path about 45% slower in most runs (Apple M-series, clang, kqueue).
    // NOLINTNEXTLINE(performance-unnecessary-value-param): keeps the run loop's code generation
    auto record_error = [&](std::exception_ptr error)
    {
        try
        {
            if (error)
            {
                std::rethrow_exception(error);
            }
        }
        catch (const std::system_error& e)
        {
            if (stopped() && e.code() == std::errc::operation_canceled)
            {
                return;
            }
            if (!p.first_error)
            {
                p.first_error = error;
            }
            stop();
        }
        catch (...)
        {
            if (!p.first_error)
            {
                p.first_error = error;
            }
            stop();
        }
    };
    std::array<poll_event, 256> events{};
    // Reuse the empty batches between drains. Reconstructing two deques on
    // every producer wake allocates their maps/blocks even for a single post.
    std::deque<task<void>> new_tasks;
    std::deque<unique_function<void()>> new_posts;
    bool inbox_buffered = false;
    unsigned local_turns = 0;
    for (;;)
    {
        profiling::scope inbox_timing(profiling::stage::inbox);
        bool inbox_deferred = p.inbox.load(std::memory_order_acquire) == implementation::inbox_state::pending;
        if (inbox_deferred || inbox_buffered)
        {
            if (inbox_deferred)
            {
                const bool take_tasks = new_tasks.empty();
                const bool take_posts = new_posts.empty();
                if (take_tasks || take_posts)
                {
                    std::scoped_lock lock(p.inbox_mutex);
                    if (take_tasks)
                    {
                        new_tasks.swap(p.incoming_tasks);
                    }
                    if (take_posts)
                    {
                        new_posts.swap(p.incoming_posts);
                    }
                    // Leave new arrivals in a category queued until its local batch drains.
                    inbox_deferred =
                        (!take_tasks && !p.incoming_tasks.empty()) || (!take_posts && !p.incoming_posts.empty());
                    p.inbox.store(
                        inbox_deferred ? implementation::inbox_state::pending : implementation::inbox_state::empty,
                        std::memory_order_relaxed
                    );
                }
            }
            if (!new_tasks.empty())
            {
                pace::io_context::implementation::promote_batch(
                    new_tasks,
                    [&](auto& work) { p.adopt_root(*this, work); }
                );
            }
            if (!new_posts.empty())
            {
                pace::io_context::implementation::promote_batch(
                    new_posts,
                    [&](auto& work) { p.posts.push_back(std::move(work)); }
                );
            }
            inbox_buffered = !new_tasks.empty() || !new_posts.empty();
        }
        inbox_timing.close();
        if (p.cancellations && p.cancellations->pending.load(std::memory_order_acquire))
        {
            record_error(p.cancellations->dispatch());
        }
        if (stopped() && !p.cancellation_started)
        {
            p.cancel_all(true);
        }
        profiling::scope post_timing(profiling::stage::post_dispatch);
        for (std::size_t i = 0, count = std::min(p.posts.size(), dispatch_limit); i < count; ++i)
        {
            auto work = std::move(p.posts.front());
            p.posts.pop_front();
            try
            {
                work();
            }
            catch (...)
            {
                record_error(std::current_exception());
            }
        }
        post_timing.close();
        profiling::scope ready_timing(profiling::stage::coroutine_execution);
        for (std::size_t i = 0, count = std::min(p.ready.size(), dispatch_limit); i < count; ++i)
        {
            auto handle = p.ready.front();
            p.ready.pop_front();
            handle.resume();
        }
        if (p.completions.pending)
        {
            p.completions.dispatch();
        }
        ready_timing.close();
        profiling::scope reap_timing(profiling::stage::root_reaping);
        while (p.completed_head)
        {
            auto h = task<void>::handle_type::from_address(p.completed_head.address());
            p.completed_head = h.promise().continuation;
            record_error(h.promise().exception);
            const auto slot = h.promise().root_index;
            p.roots[slot] = p.roots.back();
            p.roots[slot].promise().root_index = slot;
            p.roots.pop_back();
            h.destroy();
        }
        reap_timing.close();
        if (stopped())
        {
            if (!p.cancellation_started)
            {
                p.cancel_all(true);
            }
            bool inbox_empty;
            {
                std::scoped_lock lock(p.inbox_mutex);
                inbox_empty = p.incoming_tasks.empty() && p.incoming_posts.empty();
            }
            if (p.ready.empty() && !p.completions.pending && p.posts.empty() && !inbox_buffered && inbox_empty)
            {
                p.drain_sockets();
                if (p.retain_requests || !p.completions.pending)
                {
                    break;
                }
            }
            continue;
        }
        profiling::scope timer_timing(profiling::stage::timers);
        if (!p.timers.empty() || (p.callbacks && !p.callbacks->callbacks.empty()))
        {
            const auto now = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < dispatch_limit && !p.timers.empty() && p.timers.top()->deadline <= now; ++i)
            {
                p.ready.push_back(p.timers.top()->continuation);
                p.timers.pop();
            }
            for (std::size_t i = 0; i < dispatch_limit && p.callbacks && !p.callbacks->callbacks.empty(); ++i)
            {
                auto it = p.callbacks->callbacks.begin();
                if (it->first.first > now)
                {
                    break;
                }
                auto node = p.callbacks->callbacks.extract(it);
                try
                {
                    node.mapped()();
                }
                catch (...)
                {
                    record_error(std::current_exception());
                }
                if (stopped())
                {
                    break;
                }
            }
        }
        if (stopped())
        {
            continue;
        }
        poll_timeout delay;
        if (!p.ready.empty() || p.completions.pending || !p.posts.empty() || inbox_buffered || inbox_deferred
            || (p.cancellations && p.cancellations->pending.load(std::memory_order_acquire)))
        {
            delay = {0};
        }
        else if (!p.timers.empty() || (p.callbacks && !p.callbacks->callbacks.empty()))
        {
            auto deadline = p.timers.empty() ? std::chrono::steady_clock::time_point::max() : p.timers.top()->deadline;
            if (p.callbacks && !p.callbacks->callbacks.empty())
            {
                deadline = std::min(deadline, p.callbacks->callbacks.begin()->first.first);
            }
            const auto current = std::chrono::steady_clock::now();
            delay = deadline <= current ? poll_timeout{0} : poll_timeout::after(deadline - current);
        }
        int timeout = caches.poll_timeout(
            delay.milliseconds,
            [&p]() noexcept { return p.inbox.load(std::memory_order_acquire) != implementation::inbox_state::pending; }
        );
        timer_timing.close();
        // A sparse readiness notification often leads to a short chain of local work (a protocol
        // reader, an application task, then a writer). Timers and inbox work still run each turn.
        // Poll on explicit yield, after two turns, or as soon as another batch builds up.
        if (local_turns && timeout == 0 && !p.poll_after_yield && !p.completions.pending
            && p.ready.size() + p.posts.size() <= 8 && (!p.ready.empty() || !p.posts.empty()))
        {
            --local_turns;
            continue;
        }
        local_turns = 0;
        p.poll_after_yield = false;
        try
        {
            std::size_t count = 0;
            {
                implementation::inbox_wait wait(p, timeout);
                if (timeout != delay.milliseconds)
                {
                    delay = {timeout};
                }
                // A racing post can also make the wait nonblocking. Task-only loops have no descriptor
                // readiness to collect. The next bounded turn checks both inbox and timers again.
                if (timeout == 0 && !p.waiting && p.socket_operations.empty())
                {
                    continue;
                }
                count = profiling::measure(
                    timeout == 0 ? profiling::stage::poll_nonblocking : profiling::stage::poll_blocking,
                    [&] { return p.poller.wait(events, delay); }
                );
            }
            if (count && count <= 8)
            {
                local_turns = 2;
            }
            profiling::scope event_timing(profiling::stage::event_dispatch);
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto& event = events[i];
                auto* found = p.find_descriptor(event.token);
                if (!found)
                {
                    continue;
                }
                auto& state = *found;
                // A drained read subscription can stay installed while the handler waits elsewhere.
                // On epoll the next read can already be queued. Allow one unsolicited report for
                // owned read-only sockets. A second report without a new waiter drops the interest
                // so an idle descriptor cannot keep waking the loop.
                if (p.persistent_interests
                    && (((event.readable || event.error) && !state.reader)
                        || ((event.writable || event.error) && !state.writer)))
                {
                    if (event.readable && !event.error && !event.writable && !state.writer && !state.unverified
                        && state.interests == 1 && !state.deferred_read && p.poller.backend() == io_backend::epoll)
                    {
                        state.deferred_read = true;
                        continue;
                    }
                    p.update(state, event.token);
                }
                if (event.readable || event.error)
                {
                    p.finish(state, state.reader);
                }
                if (event.writable || event.error)
                {
                    p.finish(state, state.writer);
                }
                if (!p.persistent_interests && (state.reader || state.writer))
                {
                    p.update(state, event.token);
                }
            }
        }
        catch (...)
        {
            record_error(std::current_exception());
            p.drain_sockets();
            if (p.retain_requests)
            {
                break;
            }
        }
    }
}
} // namespace pace
