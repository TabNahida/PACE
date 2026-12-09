#include <pace/runtime.hpp>
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace
{
using pace::async_event;
using pace::async_mutex;
using pace::io_context;
using pace::task;
using pace::task_group;

// The error code a task fails with, or none.
template <class T>
task<std::error_code> failure_of(task<T> work)
{
    auto outcome = co_await pace::as_result(std::move(work));
    co_return outcome ? std::error_code{} : outcome.error();
}

// Lets every task that is ready now run up to its next suspension.
task<void> settle(io_context& io)
{
    for (int i = 0; i < 4; ++i)
    {
        co_await io.yield();
    }
}

// [doc:sync-frame-writer]
// Many tasks send frames over one stream. A frame is a header and a payload written separately; the mutex keeps
// another task's frame from landing between them while a write_all is suspended.
template <class Stream>
class frame_writer
{
public:
    explicit frame_writer(Stream& stream)
        : stream_(stream)
        , sending_(stream.context())
    {
    }

    pace::task<void> send(std::uint8_t channel, std::span<const std::byte> payload)
    {
        if (payload.size() > 0xffff)
        {
            throw std::length_error("frame payload too long");
        }
        const std::array header{
            static_cast<std::byte>(channel),
            static_cast<std::byte>(payload.size() >> 8),
            static_cast<std::byte>(payload.size() & 0xff),
        };
        auto held = co_await sending_.scoped_lock(); // senders take turns in the order they arrive
        co_await stream_.write_all(header);
        co_await stream_.write_all(payload);
    }

private:
    Stream& stream_;
    pace::async_mutex sending_;
};

// [doc:end]

// A stream that accepts one byte per turn of the context, as a congested socket would, so concurrent writes
// interleave unless something orders them.
class trickle_stream
{
public:
    explicit trickle_stream(io_context& io)
        : io_(io)
    {
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return io_;
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        for (const auto byte : bytes)
        {
            written.push_back(byte);
            co_await io_.yield();
        }
    }

    std::vector<std::byte> written;

private:
    io_context& io_;
};

TEST_CASE("async_mutex admits many waiters one at a time in arrival order")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            std::vector<int> order;
            int inside = 0;
            int most = 0;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto held = co_await mutex.scoped_lock();
                    for (int i = 0; i < 100; ++i)
                    {
                        (void)group.spawn(
                            [&, i]() -> task<void>
                            {
                                auto mine = co_await mutex.scoped_lock();
                                most = std::max(most, ++inside);
                                order.push_back(i);
                                co_await io.yield();
                                --inside;
                            }
                        );
                    }
                    co_await io.sleep_for(5ms);
                    CHECK(order.empty());
                    CHECK_FALSE(mutex.try_lock());
                }
            );
            std::vector<int> expected(100);
            for (int i = 0; i < 100; ++i)
            {
                expected[static_cast<std::size_t>(i)] = i;
            }
            CHECK(order == expected);
            CHECK(most == 1);
            CHECK(mutex.try_lock());
            mutex.unlock();
        }
    );
}

TEST_CASE("async_mutex takes a free mutex at once and hands it over through the ready queue")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            bool other_ran = false;
            bool resumed = false;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            other_ran = true;
                            co_return;
                        }
                    );
                    // Free: lock() completes without suspending, so the spawned task has not run.
                    co_await mutex.lock();
                    CHECK_FALSE(other_ran);
                    CHECK_FALSE(mutex.try_lock());
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await mutex.lock();
                            resumed = true;
                            mutex.unlock();
                        }
                    );
                    co_await settle(io);
                    CHECK_FALSE(resumed);
                    mutex.unlock();
                    // Never inline, and the mutex already belongs to the waiter: nobody can barge in.
                    CHECK_FALSE(resumed);
                    CHECK_FALSE(mutex.try_lock());
                    co_await io.yield();
                    CHECK(resumed);
                }
            );
            CHECK(mutex.try_lock());
            mutex.unlock();
        }
    );
}

TEST_CASE("async_mutex waiters cancelled while queued leave the queue")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            std::vector<int> order;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto held = co_await mutex.scoped_lock();
                    for (int i = 0; i < 5; ++i)
                    {
                        (void)group.spawn(
                            [&, i]() -> task<void>
                            {
                                if (i == 2)
                                {
                                    auto waiting = pace::with_deadline(
                                        pace::deadline::after(5ms),
                                        [&]() -> task<void>
                                        {
                                            auto mine = co_await mutex.scoped_lock();
                                            order.push_back(2);
                                        }
                                    );
                                    CHECK(co_await failure_of(std::move(waiting)) == std::errc::timed_out);
                                    co_return;
                                }
                                auto mine = co_await mutex.scoped_lock();
                                order.push_back(i);
                                co_await io.yield();
                            }
                        );
                    }
                    co_await io.sleep_for(30ms);
                    CHECK(order.empty());
                }
            );
            CHECK(order == std::vector<int>{0, 1, 3, 4});

            // A task group's cancel() reaches a queued waiter too.
            std::error_code code;
            REQUIRE(mutex.try_lock());
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                co_await mutex.lock();
                                mutex.unlock();
                            }
                            catch (const std::system_error& e)
                            {
                                code = e.code();
                            }
                        }
                    );
                    co_await settle(io);
                    group.cancel();
                }
            );
            CHECK(code == std::errc::operation_canceled);
            mutex.unlock();
            CHECK(mutex.try_lock());
            mutex.unlock();

            // A token cancelled inside the task, before lock(): a lock() that would wait fails without queuing...
            pace::cancellation_source cancelled;
            const auto cancelled_token = cancelled.token();
            REQUIRE(mutex.try_lock());
            bool passed = false;
            auto refused = pace::with_cancellation(
                cancelled_token,
                [&]() -> task<void>
                {
                    cancelled.request_cancellation();
                    co_await mutex.lock();
                    passed = true;
                }
            );
            CHECK(co_await failure_of(std::move(refused)) == std::errc::operation_canceled);
            CHECK_FALSE(passed);
            mutex.unlock();
            CHECK(mutex.try_lock()); // nothing was left queued
            mutex.unlock();

            // ...and a free mutex is still taken, like any operation that completes without suspending.
            pace::cancellation_source later;
            const auto later_token = later.token();
            bool took = false;
            auto free_take = pace::with_cancellation(
                later_token,
                [&]() -> task<void>
                {
                    later.request_cancellation();
                    co_await mutex.lock();
                    took = true;
                    mutex.unlock();
                }
            );
            (void)co_await failure_of(std::move(free_take));
            CHECK(took);
            CHECK(mutex.try_lock());
            mutex.unlock();
        }
    );
}

TEST_CASE("async_mutex passes the mutex on when its waiter is cancelled after the handoff")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            pace::cancellation_source source;
            std::error_code first;
            bool second = false;
            REQUIRE(mutex.try_lock());
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            const auto token = source.token();
                            auto waiting = pace::with_cancellation(
                                token,
                                [&]() -> task<void>
                                {
                                    co_await mutex.lock();
                                    mutex.unlock();
                                }
                            );
                            first = co_await failure_of(std::move(waiting));
                        }
                    );
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto held = co_await mutex.scoped_lock();
                            second = true;
                        }
                    );
                    co_await settle(io);
                    mutex.unlock();                // handed to the first waiter...
                    source.request_cancellation(); // ...which is cancelled before it runs
                }
            );
            CHECK(first == std::errc::operation_canceled);
            CHECK(second);
            CHECK(mutex.try_lock());
            mutex.unlock();
        }
    );
}

TEST_CASE("async_mutex guards unlock on scope exit, exceptions included, and move")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            bool caught = false;
            try
            {
                auto held = co_await mutex.scoped_lock();
                CHECK(held.owns_lock());
                CHECK_FALSE(mutex.try_lock());
                throw std::runtime_error("inside");
            }
            catch (const std::runtime_error&)
            {
                caught = true;
            }
            CHECK(caught);
            REQUIRE(mutex.try_lock());
            async_mutex::guard adopted(mutex, std::adopt_lock);
            auto moved = std::move(adopted);
            CHECK_FALSE(adopted.owns_lock()); // NOLINT(bugprone-use-after-move): a moved-from guard is empty
            CHECK(moved.owns_lock());
            moved.unlock();
            CHECK_FALSE(moved.owns_lock());
            moved.unlock();
            CHECK(mutex.try_lock());

            async_mutex other(io);
            async_mutex::guard first(mutex, std::adopt_lock);
            auto second = co_await other.scoped_lock();
            first = std::move(second); // releases `mutex`, owns `other`
            CHECK(mutex.try_lock());
            mutex.unlock();
            CHECK_FALSE(other.try_lock());
            async_mutex::guard empty;
            CHECK_FALSE(empty.owns_lock());
        }
    );
}

TEST_CASE("async_mutex destroyed with waiters resumes them with operation_canceled")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto mutex = std::make_unique<async_mutex>(io);
            std::vector<std::error_code> codes;
            REQUIRE(mutex->try_lock());
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto& borrowed = *mutex;
                    for (int i = 0; i < 2; ++i)
                    {
                        (void)group.spawn(
                            [&]() -> task<void>
                            {
                                try
                                {
                                    co_await borrowed.lock();
                                    codes.emplace_back();
                                }
                                catch (const std::system_error& e)
                                {
                                    codes.push_back(e.code());
                                }
                            }
                        );
                    }
                    co_await settle(io);
                    mutex->unlock(); // handed to the first waiter, which has not run yet
                    mutex.reset();
                }
            );
            REQUIRE(codes.size() == 2);
            CHECK(codes[0] == std::errc::operation_canceled);
            CHECK(codes[1] == std::errc::operation_canceled);
        }
    );
}

task<void> hold_until_stopped(async_mutex& mutex)
{
    auto held = co_await mutex.scoped_lock();
    co_await pace::sleep_for(1h);
}

task<void> record_lock(async_mutex& mutex, std::vector<std::error_code>& codes)
{
    try
    {
        co_await mutex.lock();
        mutex.unlock();
        codes.emplace_back();
    }
    catch (const std::system_error& e)
    {
        codes.push_back(e.code());
    }
}

task<void> record_lock_with_deadline(async_mutex& mutex, std::vector<std::error_code>& codes)
{
    auto waiting = pace::with_deadline(
        pace::deadline::after(1h),
        [&]() -> task<void>
        {
            co_await mutex.lock();
            mutex.unlock();
        }
    );
    codes.push_back(co_await failure_of(std::move(waiting)));
}

// A waiter whose token can be cancelled: the context's stop reaches it through that token's registration.
task<void> record_wait_with_deadline(async_event& event, std::error_code& code)
{
    auto waiting = pace::with_deadline(pace::deadline::after(1h), [&]() -> task<void> { co_await event.wait(); });
    code = co_await failure_of(std::move(waiting));
}

task<void> record_wait(async_event& event, std::error_code& code)
{
    try
    {
        co_await event.wait();
    }
    catch (const std::system_error& e)
    {
        code = e.code();
    }
}

task<void> stop_then_lock(io_context& io, async_mutex& mutex, async_event& event, std::vector<std::error_code>& codes)
{
    co_await settle(io);
    io.stop();
    event.set(); // wakes the waiter, which still fails: the context stopped
    for (int i = 0; i < 2; ++i)
    {
        try
        {
            if (i == 0)
            {
                co_await mutex.lock();
            }
            else
            {
                co_await event.wait();
            }
        }
        catch (const std::system_error& e)
        {
            codes.push_back(e.code());
        }
    }
}

TEST_CASE("async_mutex and async_event waiters see operation_canceled once the context stops")
{
    io_context io;
    async_mutex mutex(io);
    async_event event(io);
    std::vector<std::error_code> waiters;
    std::vector<std::error_code> late;
    std::error_code waited;
    // Only waiters with a cancellable token: no stop registration of the objects' own, their tokens' carry the stop.
    async_mutex guarded(io);
    async_event guarded_event(io);
    std::vector<std::error_code> guarded_waiters;
    std::error_code guarded_waited;
    io.spawn(hold_until_stopped(mutex));
    io.spawn(record_lock(mutex, waiters));
    io.spawn(record_lock_with_deadline(mutex, waiters));
    io.spawn(record_lock(mutex, waiters));
    io.spawn(record_wait(event, waited));
    io.spawn(hold_until_stopped(guarded));
    io.spawn(record_lock_with_deadline(guarded, guarded_waiters));
    io.spawn(record_wait_with_deadline(guarded_event, guarded_waited));
    io.spawn(stop_then_lock(io, mutex, event, late));
    io.run();
    REQUIRE(guarded_waiters.size() == 1);
    CHECK(guarded_waiters[0] == std::errc::operation_canceled);
    CHECK(guarded_waited == std::errc::operation_canceled);
    REQUIRE(waiters.size() == 3);
    for (const auto& code : waiters)
    {
        CHECK(code == std::errc::operation_canceled);
    }
    CHECK(waited == std::errc::operation_canceled);
    REQUIRE(late.size() == 2);
    CHECK(late[0] == std::errc::operation_canceled);
    CHECK(late[1] == std::errc::operation_canceled);
}

TEST_CASE("async_mutex and async_event refuse a context they do not belong to")
{
    // Created and destroyed where no context runs, as the objects of a context must be.
    io_context other;
    async_mutex mutex(other);
    async_event event(other);
    pace::run(
        [&](io_context&) -> task<void>
        {
            int refused = 0;
            try
            {
                co_await mutex.lock();
            }
            catch (const std::logic_error&)
            {
                ++refused;
            }
            try
            {
                co_await event.wait();
            }
            catch (const std::logic_error&)
            {
                ++refused;
            }
            CHECK(refused == 2);
        }
    );
}

TEST_CASE("async_event remembers a set until one wait consumes it")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_event event(io);
            bool other_ran = false;
            bool woke = false;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            other_ran = true;
                            co_return;
                        }
                    );
                    event.set();
                    event.set();
                    co_await event.wait(); // set before the wait: completes without suspending
                    CHECK_FALSE(other_ran);
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await event.wait(); // auto-reset: the two sets were one signal
                            woke = true;
                        }
                    );
                    co_await settle(io);
                    CHECK_FALSE(woke);
                    event.set();
                    CHECK_FALSE(woke); // never inline
                    co_await io.yield();
                    CHECK(woke);
                }
            );
        }
    );
}

TEST_CASE("async_event rejects a second waiter and survives cancelled waits")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_event event(io);
            bool rejected = false;
            bool woke = false;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await event.wait();
                            woke = true;
                        }
                    );
                    co_await settle(io);
                    try
                    {
                        co_await event.wait();
                    }
                    catch (const std::logic_error&)
                    {
                        rejected = true;
                    }
                    event.set();
                }
            );
            CHECK(rejected);
            CHECK(woke);

            // By deadline, then a set nobody waits for is kept for the next wait.
            auto timed =
                pace::with_deadline(pace::deadline::after(5ms), [&]() -> task<void> { co_await event.wait(); });
            CHECK(co_await failure_of(std::move(timed)) == std::errc::timed_out);
            event.set();
            co_await event.wait();

            // By a task group's cancel().
            std::error_code code;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                co_await event.wait();
                            }
                            catch (const std::system_error& e)
                            {
                                code = e.code();
                            }
                        }
                    );
                    co_await settle(io);
                    group.cancel();
                }
            );
            CHECK(code == std::errc::operation_canceled);

            // Cancelled after set() woke it but before it ran: the signal stays for the next wait.
            pace::cancellation_source source;
            std::error_code late;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            const auto token = source.token();
                            auto waiting =
                                pace::with_cancellation(token, [&]() -> task<void> { co_await event.wait(); });
                            late = co_await failure_of(std::move(waiting));
                        }
                    );
                    co_await settle(io);
                    event.set();
                    source.request_cancellation();
                }
            );
            CHECK(late == std::errc::operation_canceled);
            bool other_ran = false;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            other_ran = true;
                            co_return;
                        }
                    );
                    co_await event.wait();
                    CHECK_FALSE(other_ran);
                }
            );
        }
    );
}

TEST_CASE("async_event destroyed with a waiter resumes it with operation_canceled")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto event = std::make_unique<async_event>(io);
            std::error_code code;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto& borrowed = *event;
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                co_await borrowed.wait();
                            }
                            catch (const std::system_error& e)
                            {
                                code = e.code();
                            }
                        }
                    );
                    co_await settle(io);
                    event.reset();
                }
            );
            CHECK(code == std::errc::operation_canceled);

            // Woken but not yet running when it is destroyed: the same.
            event = std::make_unique<async_event>(io);
            code = {};
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto& borrowed = *event;
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                co_await borrowed.wait();
                            }
                            catch (const std::system_error& e)
                            {
                                code = e.code();
                            }
                        }
                    );
                    co_await settle(io);
                    event->set();
                    event.reset();
                }
            );
            CHECK(code == std::errc::operation_canceled);
        }
    );
}

std::vector<std::byte> payload_of(std::uint8_t channel, std::size_t size)
{
    return std::vector<std::byte>(size, static_cast<std::byte>(channel));
}

TEST_CASE("frames from many tasks leave one stream whole")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            // Without the mutex the trickling stream interleaves two writers.
            trickle_stream raw(io);
            const auto left = payload_of(1, 4);
            const auto right = payload_of(2, 4);
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&]() { return raw.write_all(left); });
                    (void)group.spawn([&]() { return raw.write_all(right); });
                    co_return;
                }
            );
            CHECK(raw.written[0] != raw.written[1]);

            trickle_stream stream(io);
            frame_writer<trickle_stream> writer(stream);
            constexpr std::uint8_t senders = 6;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    for (std::uint8_t channel = 1; channel <= senders; ++channel)
                    {
                        (void)group.spawn(
                            [&, channel]() -> task<void>
                            {
                                for (std::size_t frame = 0; frame < 3; ++frame)
                                {
                                    const auto payload = payload_of(channel, 2 + channel + frame);
                                    co_await writer.send(channel, payload);
                                }
                            }
                        );
                    }
                    co_return;
                }
            );
            std::array<std::size_t, senders + 1> frames{};
            std::size_t at = 0;
            const auto& bytes = stream.written;
            while (at < bytes.size())
            {
                REQUIRE(bytes.size() - at >= 3);
                const auto channel = std::to_integer<std::uint8_t>(bytes[at]);
                const auto size =
                    (std::to_integer<std::size_t>(bytes[at + 1]) << 8) | std::to_integer<std::size_t>(bytes[at + 2]);
                REQUIRE(channel >= 1);
                REQUIRE(channel <= senders);
                REQUIRE(bytes.size() - at - 3 >= size);
                CHECK(size == 2 + channel + frames[channel]);
                CHECK(
                    std::all_of(
                        bytes.begin() + static_cast<std::ptrdiff_t>(at + 3),
                        bytes.begin() + static_cast<std::ptrdiff_t>(at + 3 + size),
                        [&](std::byte b) { return std::to_integer<std::uint8_t>(b) == channel; }
                    )
                );
                ++frames[channel];
                at += 3 + size;
            }
            for (std::uint8_t channel = 1; channel <= senders; ++channel)
            {
                CHECK(frames[channel] == 3);
            }
        }
    );
}

// A coroutine without a PACE promise, whose frame the test owns: it has no token, and destroying it while it waits
// is what a context's teardown does to a suspended frame.
struct bare_coroutine
{
    struct promise_type
    {
        bare_coroutine get_return_object() noexcept
        {
            return {std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        std::suspend_never initial_suspend() const noexcept
        {
            return {};
        }

        std::suspend_always final_suspend() const noexcept
        {
            return {};
        }

        void return_void() const noexcept
        {
        }

        void unhandled_exception() const noexcept
        {
            std::terminate();
        }
    };

    std::coroutine_handle<promise_type> handle;
};

bare_coroutine lock_and_count(async_mutex& mutex, int& stage)
{
    stage = 1;
    co_await mutex.lock();
    stage = 2;
    mutex.unlock();
}

TEST_CASE("async_mutex waiter whose frame is destroyed while queued leaves the queue")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            async_mutex mutex(io);
            int first = 0;
            int second = 0;
            REQUIRE(mutex.try_lock());
            auto queued = lock_and_count(mutex, first);
            auto next = lock_and_count(mutex, second);
            CHECK(first == 1);
            CHECK(second == 1);
            queued.handle.destroy();
            mutex.unlock(); // to `next`: the destroyed waiter is no longer in the queue
            co_await settle(io);
            CHECK(second == 2);
            CHECK(mutex.try_lock());
            mutex.unlock();
            next.handle.destroy();
        }
    );
}

TEST_CASE("async_event counts a woken waiter that has not run yet as its one waiter")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto event = std::make_unique<async_event>(io);
            bool rejected = false;
            bool woke = false;
            co_await pace::with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto& borrowed = *event;
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await borrowed.wait();
                            woke = true;
                            event.reset(); // the woken waiter owns the event's end
                        }
                    );
                    co_await settle(io);
                    borrowed.set(); // woken, not yet running
                    try
                    {
                        co_await borrowed.wait();
                    }
                    catch (const std::logic_error&)
                    {
                        rejected = true;
                    }
                }
            );
            CHECK(rejected);
            CHECK(woke);
            CHECK_FALSE(event);
        }
    );
}

TEST_CASE("async_mutex stays exclusive while other threads cancel its waiters")
{
    for (unsigned round = 0; round < 20; ++round)
    {
        pace::run(
            [round](io_context& io) -> task<void>
            {
                async_mutex mutex(io);
                constexpr std::size_t count = 64;
                std::vector<pace::cancellation_source> sources(count);
                std::atomic<bool> go{false};
                int inside = 0;
                int most = 0;
                std::size_t finished = 0;
                std::thread canceller(
                    [&]
                    {
                        std::mt19937 random(round);
                        while (!go.load())
                        {
                            std::this_thread::yield();
                        }
                        for (std::size_t i = 0; i < count; ++i)
                        {
                            std::this_thread::sleep_for(std::chrono::microseconds(random() % 50));
                            sources[random() % count].request_cancellation();
                        }
                    }
                );
                co_await pace::with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        for (std::size_t i = 0; i < count; ++i)
                        {
                            (void)group.spawn(
                                [&, i]() -> task<void>
                                {
                                    const auto token = sources[i].token();
                                    auto turns = pace::with_cancellation(
                                        token,
                                        [&]() -> task<void>
                                        {
                                            for (int k = 0; k < 20; ++k)
                                            {
                                                auto held = co_await mutex.scoped_lock();
                                                most = std::max(most, ++inside);
                                                co_await pace::shield([&]() -> task<void> { co_await io.yield(); });
                                                --inside;
                                            }
                                        }
                                    );
                                    (void)co_await failure_of(std::move(turns));
                                    ++finished;
                                }
                            );
                        }
                        go = true;
                        co_return;
                    }
                );
                canceller.join();
                CHECK(most == 1);
                CHECK(finished == count);
                CHECK(mutex.try_lock());
                mutex.unlock();
            }
        );
    }
}
} // namespace
