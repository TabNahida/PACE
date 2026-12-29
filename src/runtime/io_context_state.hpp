#pragma once

// Internal: io_context's private state, shared by the io_context*.cpp files.
#include <pace/runtime/io_context.hpp>
#include "runtime/active_context.hpp"
#include "runtime/descriptor_map.hpp"
#include "runtime/poller.hpp"
#include "runtime/profiling.hpp"
#include "runtime/reactor_allocator.hpp"
#include "runtime/ready_queue.hpp"
#include "runtime/resource_limits.hpp"
#include "runtime/socket_io.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pace
{
inline constexpr std::size_t dispatch_limit = 256;

inline std::error_code cancelled()
{
    return std::make_error_code(std::errc::operation_canceled);
}

[[noreturn]] void throw_foreign_affinity();

inline void check_affinity(io_context* context)
{
    if (active_context != context)
    {
        throw_foreign_affinity();
    }
}

struct io_context::callback_timers
{
    using key = std::pair<std::chrono::steady_clock::time_point, std::uint64_t>;
    std::map<key, unique_function<void()>> callbacks;
    std::uint64_t next_id = 0;

    void clear() noexcept
    {
        // Extract before destroying captures: a capture may own another handle.
        while (!callbacks.empty())
        {
            auto node = callbacks.extract(callbacks.begin());
        }
    }
};

struct io_context::cancellation_records
{
    struct record
    {
        cancellation_token token;
        unique_function<void(std::error_code)> callback;
        // The owner maintains registration order for shutdown. The pending
        // queue below is separate and can be populated from any thread.
        std::uint64_t id = 0;
        record* older = nullptr;
        record* newer = nullptr;
        record* previous = nullptr;
        record* next = nullptr;
        bool queued = false;
        std::optional<cancellation_registration> wake;

        static void* operator new(std::size_t size)
        {
            return detail::promise_base::operator new(size);
        }

        static void operator delete(void* memory, std::size_t size) noexcept
        {
            detail::promise_base::operator delete(memory, size);
        }
    };

    pace::poller& poller;
    std::mutex pending_mutex;
    record* first = nullptr;
    record* last = nullptr;
    std::atomic<bool> pending{false};
    record* oldest = nullptr;
    record* newest = nullptr;
    // Handles carry a 32-bit slot index and a 32-bit generation. Only
    // the index array stays at its high-water mark. Cross-thread wakes
    // point to the separately allocated record, never to a vector slot.
    static constexpr std::uint32_t none = UINT32_MAX;

    struct slot
    {
        std::unique_ptr<record> active;
        std::uint32_t generation = 0;
        std::uint32_t next = none;
    };

    std::vector<slot> slots;
    std::uint32_t available = none;

    explicit cancellation_records(pace::poller& wake_poller)
        : poller(wake_poller)
    {
    }

    ~cancellation_records()
    {
        while (oldest)
        {
            cancel(oldest->id);
        }
    }

    // Notifications can run on any thread. The record already owns the queue
    // links, so requesting cancellation cannot allocate.
    void enqueue(record& entry) noexcept
    {
        bool notify;
        {
            std::scoped_lock lock(pending_mutex);
            notify = !first;
            entry.queued = true;
            entry.previous = last;
            if (last)
            {
                last->next = &entry;
            }
            else
            {
                first = &entry;
            }
            last = &entry;
            if (notify)
            {
                pending.store(true, std::memory_order_release);
            }
        }
        if (notify)
        {
            poller.wake();
        }
    }

    void unlink(record& entry) noexcept
    {
        if (entry.previous)
        {
            entry.previous->next = entry.next;
        }
        else
        {
            first = entry.next;
        }
        if (entry.next)
        {
            entry.next->previous = entry.previous;
        }
        else
        {
            last = entry.previous;
        }
        entry.queued = false;
        if (!first)
        {
            pending.store(false, std::memory_order_relaxed);
        }
    }

    std::uint64_t take_pending() noexcept
    {
        if (!pending.load(std::memory_order_acquire))
        {
            return 0;
        }
        std::scoped_lock lock(pending_mutex);
        if (!first)
        {
            return 0;
        }
        const auto id = first->id;
        unlink(*first);
        return id;
    }

    // Only the owner changes these links. Keep shutdown in registration order.
    void append(record& entry) noexcept
    {
        if (newest)
        {
            newest->newer = &entry;
        }
        else
        {
            oldest = &entry;
        }
        entry.older = newest;
        newest = &entry;
    }

    void detach(record& entry) noexcept
    {
        if (entry.older)
        {
            entry.older->newer = entry.newer;
        }
        else
        {
            oldest = entry.newer;
        }
        if (entry.newer)
        {
            entry.newer->older = entry.older;
        }
        else
        {
            newest = entry.older;
        }
        // Wait for any notifier before releasing the record. Once reset
        // returns, only the reactor can change this record's queued flag.
        entry.wake.reset();
        if (entry.queued)
        {
            std::scoped_lock lock(pending_mutex);
            unlink(entry);
        }
    }

    record& add()
    {
        auto entry = std::make_unique<record>();
        if (available == none)
        {
            if (slots.size() == none)
            {
                throw std::overflow_error("cancellation identity exhausted");
            }
            slots.emplace_back();
            available = static_cast<std::uint32_t>(slots.size() - 1);
        }
        auto& place = slots[available];
        entry->id = (std::uint64_t{++place.generation} << 32) | available;
        available = place.next;
        place.active = std::move(entry);
        append(*place.active);
        return *place.active;
    }

    std::unique_ptr<record> extract(std::uint64_t id) noexcept
    {
        const auto index = static_cast<std::uint32_t>(id);
        auto& place = slots[index];
        if (place.generation != (id >> 32) || !place.active)
        {
            return {};
        }
        auto entry = std::move(place.active);
        // A handle may survive its callback. Retire a slot before wraparound.
        if (place.generation < UINT32_MAX)
        {
            place.next = available;
            available = index;
        }
        detach(*entry);
        return entry;
    }

    void cancel(std::uint64_t id) noexcept
    {
        (void)extract(id);
    }

    std::exception_ptr dispatch(bool shutdown = false)
    {
        std::exception_ptr failure;
        for (std::size_t i = 0; shutdown || i < dispatch_limit; ++i)
        {
            auto id = take_pending();
            if (!id && shutdown && oldest)
            {
                id = oldest->id;
            }
            if (!id)
            {
                break;
            }
            // Extract before invoking a callback that may unregister other records.
            auto node = extract(id);
            auto& entry = *node;
            auto error = entry.token.error();
            // Shutdown supplies a reason only if the source has none of its own.
            if (shutdown && !error)
            {
                error = cancelled();
            }
            try
            {
                entry.callback(error);
            }
            catch (...)
            {
                if (!failure)
                {
                    failure = std::current_exception();
                }
            }
        }
        return failure;
    }
};

// What remote_access hands out: it outlives the context, so a holder on another thread can find out whether the
// context still accepts work instead of touching a destroyed one.
struct remote_access::anchor
{
    std::mutex mutex;
    io_context* context = nullptr; // Cleared first thing in ~io_context.
    bool shut_down = false;        // Listeners have been notified.
    std::vector<std::weak_ptr<listener>> listeners;
};

struct io_context::implementation
{
    const resource_profile profile;
    const detail::resource_limits limits;
    pace::poller poller;
    const bool persistent_interests;
    const bool completion_io;

    implementation(io_backend backend, resource_profile selected)
        : profile(selected)
        , limits(detail::limits_for(selected))
        , poller(pace::poller::supports_persistent, backend)
        , persistent_interests(poller.persistent())
        , completion_io(poller.completion_io())
    {
    }

    std::atomic<bool> running{false};
    bool has_run = false;
    bool poll_after_yield = false;
    bool cancellation_started = false;
    std::shared_ptr<cancellation_records> cancellations;
    std::mutex inbox_mutex;
    enum class inbox_state
    {
        empty,
        pending,
        waiting,
    };
    std::atomic<inbox_state> inbox{inbox_state::empty};
    std::size_t inbox_wakes = 0;
    std::deque<task<void>> incoming_tasks;
    std::deque<unique_function<void()>> incoming_posts;
    // Notifies the remote_access listeners once (remote.cpp).
    void notify_shutdown() noexcept;

    // Called with inbox_mutex held, after enqueue.
    bool mark_inbox() noexcept
    {
        if (inbox.load(std::memory_order_relaxed) == inbox_state::pending)
        {
            return false;
        }
        if (limits.wake_only_when_waiting)
        {
            if (inbox.exchange(inbox_state::pending, std::memory_order_release) != inbox_state::waiting)
            {
                return false;
            }
        }
        else
        {
            inbox.store(inbox_state::pending, std::memory_order_release);
        }
        ++inbox_wakes;
        return true;
    }

    // Share one atomic with producers. A post racing the transition to sleep either prevents the wait or wakes it.
    // On return never erase a post that arrived during the wait, including a wait that threw.
    struct inbox_wait
    {
        implementation& owner;
        bool armed = false;

        inbox_wait(implementation& context, int& timeout) noexcept
            : owner(context)
        {
            if (timeout != 0 && owner.limits.wake_only_when_waiting)
            {
                auto expected = inbox_state::empty;
                armed = owner.inbox.compare_exchange_strong(expected, inbox_state::waiting, std::memory_order_acq_rel);
                if (!armed)
                {
                    timeout = 0;
                }
            }
        }

        inbox_wait(const inbox_wait&) = delete;
        inbox_wait& operator=(const inbox_wait&) = delete;

        ~inbox_wait()
        {
            if (armed)
            {
                auto expected = inbox_state::waiting;
                owner.inbox.compare_exchange_strong(expected, inbox_state::empty, std::memory_order_relaxed);
            }
        }
    };

    template <class Work, class Promote>
    static void promote_batch(std::deque<Work>& batch, Promote promote)
    {
        if (batch.size() <= dispatch_limit)
        {
            for (auto& work : batch)
            {
                promote(work);
            }
            batch.clear();
            return;
        }
        for (std::size_t i = 0; i < dispatch_limit; ++i)
        {
            promote(batch.front());
            batch.pop_front();
        }
    }

    std::deque<unique_function<void()>> posts;
    ready_queue ready;

    std::vector<task<void>::handle_type> roots;

    void adopt_root(io_context& io, task<void>& work, bool start_inline = false)
    {
        const auto handle = work.release();
        if (!handle)
        {
            return;
        }
        auto& promise = handle.promise();
        promise.root_index = roots.size();
        try
        {
            roots.push_back(handle);
            if (!start_inline)
            {
                ready.push_back(handle);
            }
        }
        catch (...)
        {
            if (roots.size() > promise.root_index)
            {
                roots.pop_back();
            }
            handle.destroy();
            throw;
        }
        promise.root_context = &io;
        if (start_inline)
        {
            handle.resume();
        }
    }

    std::coroutine_handle<> completed_head{};
    std::exception_ptr first_error;

    // Dispatch native socket completions and a bounded number of protocol
    // writers together. Keep one test on the ordinary task-only path.
    struct completion_batch
    {
        socket_io* head = nullptr;
        socket_io* tail = nullptr;
        std::size_t count = 0;
        bool pending = false;
        std::array<std::coroutine_handle<>, 64> writers{};

        void dispatch();
    } completions;

    bool retain_requests = false;

    void drain_sockets() noexcept;

    struct service
    {
        std::shared_ptr<const void> key;
        std::shared_ptr<void> value;
    };

    std::unordered_map<const void*, service> services;

    // Submitted completion-based operations, linked through the operations themselves per descriptor: registering
    // and retiring one is a direct index and two pointer updates, with no allocation after the table has grown.
    descriptor_map<socket_io*> socket_operations;
    std::size_t socket_operation_count = 0;

    // Throws std::bad_alloc when the descriptor table cannot grow; nothing is registered then.
    void register_operation(socket_io& operation)
    {
        auto& head = socket_operations.slot(operation.fd);
        operation.previous_on_descriptor = nullptr;
        operation.next = head;
        if (head)
        {
            head->previous_on_descriptor = &operation;
        }
        head = &operation;
        ++socket_operation_count;
    }

    void retire_operation(socket_io& operation) noexcept
    {
        auto* const previous = std::exchange(operation.previous_on_descriptor, nullptr);
        auto* const next = std::exchange(operation.next, nullptr);
        if (next)
        {
            next->previous_on_descriptor = previous;
        }
        if (previous)
        {
            previous->next = next;
        }
        else if (next)
        {
            socket_operations.slot(operation.fd) = next; // An existing entry: does not allocate.
        }
        else
        {
            socket_operations.erase(operation.fd);
        }
        --socket_operation_count;
    }

    // Calls `visit` for each submitted operation on `fd`. `visit` may retire the operation it is given.
    template <class Visit>
    void each_operation(native_socket_type fd, Visit visit)
    {
        auto* const head = socket_operations.find(fd);
        for (auto* operation = head ? *head : nullptr; operation;)
        {
            auto* const next = operation->next;
            visit(*operation);
            operation = next;
        }
    }

    // Calls `visit` for every submitted operation. `visit` must not retire any.
    template <class Visit>
    void each_operation(Visit visit)
    {
        socket_operations.for_each(
            [&](native_socket_type, socket_io* head)
            {
                for (auto* operation = head; operation; operation = operation->next)
                {
                    visit(*operation);
                }
            }
        );
    }

    struct fd_state
    {
        io_awaiter* reader = nullptr;
        io_awaiter* writer = nullptr;
        native_socket_type fd = invalid_socket;
        unsigned interests = 0;
        std::uint64_t token = 0;
        // The last wait came from the public wait_* functions, so the descriptor may since have been closed and its
        // number reused without release_socket: `interests` no longer proves what the backend holds.
        bool unverified = false;
        // A level-triggered readable event can race a queued continuation
        // between two owned reads. Give it one turn to consume or re-arm.
        bool deferred_read = false;
    };

    // Dense reusable slots: event dispatch is a checked array lookup instead
    // of a second node-based hash lookup. Generations reject stale OS events.
    std::vector<fd_state> descriptors;
    std::vector<std::uint32_t> free_descriptors;
    // Suspended readiness waits. Zero means a poll could deliver nothing that anyone awaits.
    std::size_t waiting = 0;
    // The slot token of each descriptor with a record; 0 for none (a token's generation is never 0).
    descriptor_map<std::uint64_t> tokens;

    // Cancellation can remove any sleeper, including thousands at once. Keep
    // its slot in the coroutine frame to avoid a scan and heap rebuild.
    struct timer_queue
    {
        std::vector<timer_awaiter*> heap;

        bool empty() const noexcept
        {
            return heap.empty();
        }

        timer_awaiter* top() const noexcept
        {
            return heap.front();
        }

        void place(std::size_t slot, timer_awaiter* timer) noexcept
        {
            heap[slot] = timer;
            timer->heap_index = slot;
        }

        void sift_up(std::size_t slot, timer_awaiter* timer) noexcept
        {
            while (slot)
            {
                const auto parent = (slot - 1) / 2;
                if (heap[parent]->deadline <= timer->deadline)
                {
                    break;
                }
                place(slot, heap[parent]);
                slot = parent;
            }
            place(slot, timer);
        }

        void push(timer_awaiter* timer)
        {
            heap.push_back(timer);
            sift_up(heap.size() - 1, timer);
        }

        bool erase(timer_awaiter* timer) noexcept
        {
            auto slot = timer->heap_index;
            if (slot >= heap.size() || heap[slot] != timer)
            {
                return false;
            }
            auto* last = heap.back();
            heap.pop_back();
            timer->heap_index = static_cast<std::size_t>(-1);
            if (slot == heap.size())
            {
                return true;
            }
            if (slot && last->deadline < heap[(slot - 1) / 2]->deadline)
            {
                sift_up(slot, last);
                return true;
            }
            while (slot < heap.size() / 2)
            {
                auto child = 2 * slot + 1;
                if (child + 1 < heap.size() && heap[child + 1]->deadline < heap[child]->deadline)
                {
                    ++child;
                }
                if (last->deadline <= heap[child]->deadline)
                {
                    break;
                }
                place(slot, heap[child]);
                slot = child;
            }
            place(slot, last);
            return true;
        }

        void pop() noexcept
        {
            erase(top());
        }
    } timers;

    std::shared_ptr<callback_timers> callbacks;

#ifdef _WIN32
    // Pending wait_handle operations by key. A thread-pool callback reports a signaled handle by posting its key;
    // a key that is no longer here (cancelled or stopped meanwhile) is ignored.
    std::unordered_map<std::uint64_t, handle_awaiter*> handle_waits;
    std::uint64_t next_handle_wait = 0;

    static void CALLBACK handle_signaled(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) noexcept;
    void complete_handle_wait(std::uint64_t id);
    void cancel_handle_wait(handle_awaiter& operation, std::error_code error, bool resume = true);
#endif

    fd_state* find_descriptor(std::uint64_t token) noexcept
    {
        const auto index = static_cast<std::uint32_t>(token);
        if (index >= descriptors.size())
        {
            return nullptr;
        }
        auto& state = descriptors[index];
        return state.fd != invalid_socket && state.token == token ? &state : nullptr;
    }

    std::uint64_t add_descriptor(native_socket_type fd)
    {
        std::uint32_t index;
        if (!free_descriptors.empty())
        {
            index = free_descriptors.back();
            free_descriptors.pop_back();
        }
        else
        {
            if (descriptors.size() == UINT32_MAX)
            {
                throw std::overflow_error("descriptor slots exhausted");
            }
            if (descriptors.size() == descriptors.capacity())
            {
                const auto capacity = std::max<std::size_t>(16, descriptors.size() * 2);
                free_descriptors.reserve(capacity);
                descriptors.reserve(capacity);
            }
            index = static_cast<std::uint32_t>(descriptors.size());
            descriptors.emplace_back();
        }
        auto& state = descriptors[index];
        const auto generation = (state.token >> 32) + 1;
        state.fd = fd;
        state.token = (generation << 32) | index;
        return state.token;
    }

    void erase_descriptor(std::uint64_t token) noexcept
    {
        if (auto* state = find_descriptor(token))
        {
            // Retire an exhausted slot so its previous tokens cannot recur.
            *state = {.token = token};
            if ((token >> 32) != UINT32_MAX)
            {
                free_descriptors.push_back(static_cast<std::uint32_t>(token));
            }
        }
    }

    void finish(fd_state& state, io_awaiter* operation, std::error_code error = {})
    {
        if (!operation)
        {
            return;
        }
        operation->error = error;
        ready.push_back(operation->continuation);
        --waiting;
        // wait_ready owns both slots. Clear both before another direction from
        // the same event (or cancel_all) can enqueue the continuation again.
        if (state.reader == operation)
        {
            state.reader = nullptr;
        }
        if (state.writer == operation)
        {
            state.writer = nullptr;
        }
    }

    // Out of line (io_context_cancellation.cpp): run() calls it once, at shutdown. Inlined into run(), the
    // shutdown notification it makes slowed the yield hot path by about 20% (Apple M-series, clang, kqueue).
    void cancel_all(bool running_on_owner);

    // `force` skips the interest cache: the backend is asked again even when the recorded interests already match.
    // The native pollers then repair a registration the kernel dropped when the descriptor was closed.
    void update(fd_state& state, std::uint64_t token, bool force = false)
    {
        const unsigned interests = (state.reader ? 1U : 0U) | (state.writer ? 2U : 0U);
        if (persistent_interests && !force)
        {
            if (interests == state.interests)
            {
                return;
            }
        }
        try
        {
            poller.update(
                state.fd,
                state.reader != nullptr,
                state.writer != nullptr,
                token,
                state.interests ? poll_registration::present : poll_registration::absent
            );
        }
        catch (...)
        {
            // A failed kqueue update drops every filter of the descriptor. Forget the recorded interests so the
            // next wait registers again instead of trusting a subscription that no longer exists.
            if (poller.backend() == io_backend::kqueue)
            {
                state.interests = 0;
            }
            throw;
        }
        state.interests = interests;
    }

    // remote_access state.
    const std::shared_ptr<remote_access::anchor> anchor = std::make_shared<remote_access::anchor>();
    // The never-cancelled token behind remote_access::on_cancel_or_stop, created on first use.
    std::optional<cancellation_source> stop_only;
};
} // namespace pace
