#include <pace/runtime/run.hpp>
#include <pace/runtime/runtime.hpp>
#include "runtime/descriptor_map.hpp"
#include "runtime/frame_pool.hpp"
#include "runtime/idle_cache.hpp"
#include "runtime/poller.hpp"
#include "runtime/profiling.hpp"
#include "runtime/random_bytes.hpp"
#include "runtime/reactor_allocator.hpp"
#include "runtime/reactor_signal.hpp"
#include "runtime/ready_queue.hpp"
#include "runtime/resource_limits.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/event.h>
#endif
#if defined(__linux__)
#include <cstdio>
#include <filesystem>
#include <fstream>

#include <sys/eventfd.h>
#endif

using namespace std::chrono_literals;

namespace
{
using pace::test::require;

struct completion_signal
{
    std::mutex mutex;
    std::condition_variable condition;
    std::size_t completed = 0;

    void arrive()
    {
        {
            std::lock_guard lock(mutex);
            ++completed;
        }
        condition.notify_one();
    }

    void wait_for(std::size_t target)
    {
        std::unique_lock lock(mutex);
        require(
            condition.wait_for(lock, 2s, [&] { return completed >= target; }),
            "submission did not wake and complete on its reactor"
        );
    }
};

struct loop_thread
{
    pace::io_context& context;
    std::exception_ptr failure;
    std::thread thread;

    explicit loop_thread(pace::io_context& io)
        : context(io)
        , thread(
              [this]
              {
                  try
                  {
                      context.run();
                  }
                  catch (...)
                  {
                      failure = std::current_exception();
                  }
              }
          )
    {
    }

    ~loop_thread()
    {
        context.stop();
        if (thread.joinable())
        {
            thread.join();
        }
    }

    void finish()
    {
        context.stop();
        thread.join();
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }
};

struct thread_group
{
    std::vector<std::thread> threads;

    ~thread_group()
    {
        join();
    }

    void join()
    {
        for (auto& thread : threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }
    }
};

pace::task<void> mixed_task(
    pace::io_context& io,
    std::vector<unsigned>& visits,
    std::size_t id,
    completion_signal& completed
)
{
    require(pace::io_context::current() == &io, "spawn resumed on the wrong reactor");
    co_await io.yield();
    ++visits[id];
    completed.arrive();
}

void mixed_concurrent_submissions(pace::resource_profile profile)
{
    pace::io_context io(pace::io_backend::automatic, profile);
    constexpr std::size_t producers = 4, per_producer = 64;
    std::vector<unsigned> visits(producers * per_producer * 2);
    completion_signal completed;
    loop_thread runner(io);
    std::mutex failure_mutex;
    std::exception_ptr failure;
    thread_group submissions;
    for (std::size_t producer = 0; producer < producers; ++producer)
    {
        submissions.threads.emplace_back(
            [&, producer]
            {
                try
                {
                    for (std::size_t n = 0; n < per_producer; ++n)
                    {
                        const auto id = (producer * per_producer + n) * 2;
                        auto submit_post = [&]
                        {
                            io.post(
                                [&, id]
                                {
                                    require(pace::io_context::current() == &io, "post ran on the wrong reactor");
                                    ++visits[id];
                                    completed.arrive();
                                }
                            );
                        };
                        // Exercise both incoming queues becoming nonempty first.
                        if ((producer + n) % 2 == 0)
                        {
                            submit_post();
                        }
                        io.spawn(mixed_task(io, visits, id + 1, completed));
                        if ((producer + n) % 2 != 0)
                        {
                            submit_post();
                        }
                    }
                }
                catch (...)
                {
                    std::lock_guard lock(failure_mutex);
                    if (!failure)
                    {
                        failure = std::current_exception();
                    }
                }
            }
        );
    }
    submissions.join();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    completed.wait_for(visits.size());
    runner.finish();
    for (const auto count : visits)
    {
        require(count == 1, "mixed submission was lost or executed twice");
    }
}

pace::task<void> wake_round(pace::io_context& io, completion_signal& completed)
{
    co_await io.sleep_for(1ms);
    completed.arrive();
}

void repeated_sleep_and_wake(pace::resource_profile profile)
{
    pace::io_context io(pace::io_backend::automatic, profile);
    completion_signal completed;
    loop_thread runner(io);
    for (std::size_t round = 0; round < 24; ++round)
    {
        // Let the preceding inbox drain before creating the next wakeup.
        // This is a liveness test; no scheduling latency is asserted.
        std::this_thread::sleep_for(1ms);
        if (round % 2 == 0)
        {
            io.spawn(wake_round(io, completed));
        }
        else
        {
            io.post([&] { io.spawn(wake_round(io, completed)); });
        }
        completed.wait_for(round + 1);
    }
    runner.finish();
    require(completed.completed == 24, "sleep/wake round executed more than once");
}

pace::task<void> due_timer(pace::io_context& io, bool& fired)
{
    co_await io.sleep_for(0ms);
    fired = true;
}

pace::task<void> continuously_ready(pace::io_context& io, const bool& timer_fired, unsigned& yields)
{
    while (!timer_fired && yields < 4096)
    {
        ++yields;
        co_await io.yield();
    }
    require(timer_fired, "ready coroutines starved a due timer");
    io.stop();
}

void timer_fairness_with_ready_work()
{
    pace::io_context io;
    bool timer_fired = false;
    unsigned yields = 0, posts = 0;
    std::function<void()> ready_post = [&]
    {
        if (timer_fired)
        {
            return;
        }
        require(++posts < 4096, "ready callbacks starved a due timer");
        io.post(ready_post);
    };
    io.post(ready_post);
    io.spawn(due_timer(io, timer_fired));
    io.spawn(continuously_ready(io, timer_fired, yields));
    io.run();
    // Both queues remain ready until the timer runs. Bound by dispatch turns,
    // not wall-clock latency, so slow or oversubscribed CI machines still pass.
    require(
        timer_fired && yields > 0 && yields < 4096 && posts > 0 && posts < 4096,
        "due timer must make progress while callbacks and coroutines are ready"
    );
}

pace::task<void> signal_wait(pace::detail::reactor_signal& signal, int& resumed, bool& notifying)
{
    co_await signal.wait();
    require(!notifying, "protocol signal resumed inline inside a callback");
    ++resumed;
}

pace::task<void> signal_deadline(pace::io_context& io, pace::detail::reactor_signal& signal, int& resumed)
{
    co_await signal.wait(std::chrono::steady_clock::now() + 2ms);
    ++resumed;
    signal.notify(); // The expired waiter must already be unlinked.
    io.stop();
}

pace::task<void> signal_notify(
    pace::io_context& io,
    pace::detail::reactor_signal& signal,
    int& resumed,
    bool& notifying
)
{
    co_await io.yield();
    notifying = true;
    signal.notify();
    signal.notify();
    notifying = false;
    co_await io.yield();
    require(resumed == 2, "protocol signal must resume each waiter exactly once");
    io.stop();
}

void protocol_signals()
{
    {
        pace::io_context io;
        pace::detail::reactor_signal signal(io);
        int resumed = 0;
        bool notifying = false;
        io.spawn(signal_wait(signal, resumed, notifying));
        io.spawn(signal_wait(signal, resumed, notifying));
        io.spawn(signal_notify(io, signal, resumed, notifying));
        io.run();
        require(resumed == 2, "protocol waiters did not complete");
    }
    {
        pace::io_context io;
        pace::detail::reactor_signal signal(io);
        int resumed = 0;
        io.spawn(signal_deadline(io, signal, resumed));
        io.run();
        require(resumed == 1, "protocol deadline did not fire");
    }
}

void cancel_sleepers_out_of_order()
{
    pace::io_context io;
    pace::cancellation_source source;
    constexpr int count = 97;
    const auto start = std::chrono::steady_clock::now() + 20ms;
    std::vector<int> fired;
    int cancelled = 0;
    auto sleeper = [&](int rank) -> pace::task<void>
    {
        auto timer = io.sleep_for(0ms);
        timer.deadline = start + rank * 100us;
        try
        {
            co_await timer;
            require(rank % 3 == 0, "cancelled sleeper fired");
            fired.push_back(rank);
        }
        catch (const std::system_error& e)
        {
            require(rank % 3 != 0 && e.code() == std::errc::operation_canceled, "unexpected sleep cancellation");
            ++cancelled;
        }
        if (fired.size() + cancelled == count)
        {
            io.stop();
        }
    };
    for (int i = 0; i < count; ++i)
    {
        const int rank = i * 31 % count;
        auto work = sleeper(rank);
        if (rank % 3)
        {
            work = pace::task_access::bind(std::move(work), source.token());
        }
        io.spawn(std::move(work));
    }
    // This root runs after every sleeper has suspended. Cancellation erases
    // interleaved slots while the remaining timers must retain deadline order.
    auto cancel = [&]() -> pace::task<void>
    {
        source.request_cancellation();
        co_return;
    };
    io.spawn(cancel());
    io.run();
    std::vector<int> expected;
    for (int rank = 0; rank < count; rank += 3)
    {
        expected.push_back(rank);
    }
    require(fired == expected, "partial cancellation reordered or lost surviving timers");
}

void cancellable_callback_timers()
{
    pace::io_context::timer_handle survivor;
    std::weak_ptr<int> released;
    {
        pace::io_context io;
        auto capture = std::make_shared<int>(42);
        released = capture;
        survivor = io.call_after(24h, [capture] {});
        capture.reset();
        require(!released.expired(), "armed timer must own its callback");
        survivor.cancel();
        require(released.expired(), "cancel must release callback immediately");
        capture = std::make_shared<int>(1);
        released = capture;
        survivor = io.call_after(24h, [capture] {});
        capture.reset();
    }
    require(released.expired(), "context destruction must release callback");
    survivor.cancel(); // An expired context must never be dereferenced.
    {
        pace::io_context io;
        std::vector<int> order;
        const auto now = std::chrono::steady_clock::now();
        auto cancelled = io.call_at(now, [&] { order.push_back(99); });
        auto first = io.call_at(now, [&] { order.push_back(1); });
        auto moved = std::move(first);
        first.cancel();
        auto second = io.call_at(
            now,
            [&]
            {
                order.push_back(2);
                io.stop();
            }
        );
        cancelled.cancel();
        io.run();
        require(order == std::vector<int>{1, 2}, "timers must fire once in deadline/registration order");
    }
    {
        pace::io_context io;
        auto other = std::make_shared<pace::io_context::timer_handle>(io.call_after(24h, [] {}));
        auto outer = io.call_after(24h, [other] {});
        other.reset();
        outer.cancel(); // Capture destruction cancels another timer reentrantly.
        bool fired = false;
        auto pending = io.call_after(0ms, [&] { fired = true; });
        io.stop();
        io.run();
        require(!fired, "stop discards callbacks without firing");
    }
    {
        pace::io_context io;
        auto error = io.call_after(0ms, [] { throw std::runtime_error("callback timer failure"); });
        bool caught = false;
        try
        {
            io.run();
        }
        catch (const std::runtime_error&)
        {
            caught = true;
        }
        require(caught, "timer callback errors must reach run");
    }
    {
        pace::io_context io;
        pace::io_context::timer_handle again;
        unsigned fires = 0, posts = 0;
        std::function<void()> repeat = [&]
        {
            ++fires;
            again = io.call_at(std::chrono::steady_clock::time_point::min(), repeat);
        };
        again = io.call_at(std::chrono::steady_clock::time_point::min(), repeat);
        std::function<void()> progress = [&]
        {
            if (++posts == 3)
            {
                require(fires > 0, "due callbacks must progress");
                io.stop();
            }
            else
            {
                io.post(progress);
            }
        };
        io.post(progress);
        io.run();
        require(posts == 3 && fires <= 512, "callbacks must not starve reactor work");
    }
}

pace::task<void> counted_cancellation(
    pace::io_context& io,
    unsigned& cancelled,
    unsigned& destroyed,
    completion_signal& started
)
{
    struct lifetime
    {
        unsigned& count;

        ~lifetime()
        {
            ++count;
        }
    } cleanup{destroyed};

    started.arrive();
    try
    {
        co_await io.sleep_for(24h);
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::operation_canceled, "unexpected shutdown error");
        ++cancelled;
    }
}

void shutdown_exactly_once()
{
    pace::io_context io;
    std::array<unsigned, 32> cancelled{}, destroyed{};
    std::array<unsigned, 300> posted{};
    completion_signal started;
    for (std::size_t i = 0; i < cancelled.size(); ++i)
    {
        io.spawn(counted_cancellation(io, cancelled[i], destroyed[i], started));
    }
    for (auto& count : posted)
    {
        io.post([&count] { ++count; });
    }
    loop_thread runner(io);
    started.wait_for(cancelled.size());
    thread_group stopping;
    for (unsigned i = 0; i < 3; ++i)
    {
        stopping.threads.emplace_back(
            [&]
            {
                for (unsigned n = 0; n < 8; ++n)
                {
                    io.stop();
                }
            }
        );
    }
    stopping.join();
    runner.finish();
    for (std::size_t i = 0; i < cancelled.size(); ++i)
    {
        require(cancelled[i] == 1 && destroyed[i] == 1, "shutdown must resume and destroy each task once");
    }
    for (const auto count : posted)
    {
        require(count == 1, "shutdown lost or repeated an accepted post");
    }

    // Stopping before run must also drain every already accepted callback.
    pace::io_context stopped;
    unsigned drained = 0;
    for (unsigned i = 0; i < 300; ++i)
    {
        stopped.post([&] { ++drained; });
    }
    stopped.stop();
    stopped.stop();
    stopped.run();
    require(drained == 300, "stop before run must drain callbacks across batch boundaries");
}

void cancellation_batch_with_unregistration()
{
    pace::io_context io;
    pace::cancellation_source source;
    constexpr std::size_t count = 600;
    std::array<pace::io_context::cancellation_handle, count> registrations;
    std::array<unsigned, count> calls{};
    unsigned delivered = 0;
    io.post(
        [&]
        {
            for (std::size_t i = 0; i < registrations.size(); ++i)
            {
                registrations[i] = io.on_cancel(
                    source.token(),
                    [&, i](std::error_code error)
                    {
                        require(error == std::errc::operation_canceled, "wrong scheduled cancellation reason");
                        ++calls[i];
                        if (i == 0)
                        {
                            registrations.back().cancel();
                        }
                        if (++delivered == registrations.size() - 1)
                        {
                            io.stop();
                        }
                    }
                );
            }
            std::thread requester([&] { source.request_cancellation(); });
            requester.join();
        }
    );
    io.run();
    require(calls.back() == 0, "unregistered cancellation callback was delivered");
    for (std::size_t i = 0; i < calls.size() - 1; ++i)
    {
        require(calls[i] == 1, "queued cancellations must be delivered exactly once");
    }
}

void shutdown_preserves_pending_timeout_reasons()
{
    pace::io_context io;
    pace::cancellation_source deadline_source;
    pace::cancellation_source untouched_source;
    constexpr std::size_t count = 257; // One beyond a normal cancellation dispatch turn.
    std::array<pace::io_context::cancellation_handle, count> registrations;
    pace::io_context::cancellation_handle untouched_registration;
    std::array<std::error_code, count> reasons{};
    std::error_code untouched_reason;
    std::size_t delivered = 0;
    io.post(
        [&]
        {
            untouched_registration =
                io.on_cancel(untouched_source.token(), [&](std::error_code reason) { untouched_reason = reason; });
            for (std::size_t i = 0; i < count; ++i)
            {
                registrations[i] = io.on_cancel(
                    deadline_source.token(),
                    [&, i](std::error_code reason)
                    {
                        reasons[i] = reason;
                        if (++delivered == 1)
                        {
                            io.stop();
                        }
                    }
                );
            }
            require(deadline_source.request_timeout(), "timeout request was not accepted");
        }
    );
    io.run();
    require(delivered == count, "shutdown dropped a pending timeout callback");
    for (const auto& reason : reasons)
    {
        require(reason == std::errc::timed_out, "shutdown overwrote a pending timeout reason");
    }
    require(untouched_reason == std::errc::operation_canceled, "shutdown did not cancel the untouched source");
}

struct datagram_pair
{
    std::array<pace::native_socket_type, 2> sockets{pace::invalid_socket, pace::invalid_socket};

    datagram_pair()
    {
        pace::initialize_sockets();
        try
        {
#if !defined(_WIN32)
            // Local socket pairs avoid port allocation and external networking.
            require(::socketpair(AF_UNIX, SOCK_DGRAM, 0, sockets.data()) == 0, "poller test socket pair creation");
            for (const auto socket : sockets)
            {
                const int flags = ::fcntl(socket, F_GETFL, 0);
                require(
                    flags >= 0 && ::fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0,
                    "poller test nonblocking mode"
                );
            }
#else
            std::array<sockaddr_in, 2> addresses{};
            for (std::size_t i = 0; i < sockets.size(); ++i)
            {
                sockets[i] = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                require(sockets[i] != pace::invalid_socket, "poller test socket creation");
                addresses[i].sin_family = AF_INET;
                addresses[i].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                require(
                    ::bind(sockets[i], reinterpret_cast<const sockaddr*>(&addresses[i]), sizeof(addresses[i])) == 0,
                    "poller test bind"
                );
                int length = sizeof(addresses[i]);
                u_long nonblocking = 1;
                require(::ioctlsocket(sockets[i], FIONBIO, &nonblocking) == 0, "poller test nonblocking mode");
                require(
                    ::getsockname(sockets[i], reinterpret_cast<sockaddr*>(&addresses[i]), &length) == 0,
                    "poller test local endpoint"
                );
            }
            for (std::size_t i = 0; i < sockets.size(); ++i)
            {
                require(
                    ::connect(sockets[i], reinterpret_cast<const sockaddr*>(&addresses[1 - i]), sizeof(addresses[0]))
                        == 0,
                    "poller test UDP connect"
                );
            }
#endif
        }
        catch (...)
        {
            close();
            throw;
        }
    }

    datagram_pair(const datagram_pair&) = delete;

    ~datagram_pair()
    {
        close();
    }

    void close() noexcept
    {
        for (auto& socket : sockets)
        {
            if (socket == pace::invalid_socket)
            {
                continue;
            }
#if defined(_WIN32)
            ::closesocket(socket);
#else
            ::close(socket);
#endif
            socket = pace::invalid_socket;
        }
    }

    void send()
    {
        const char value = 7;
#if defined(_WIN32)
        require(::send(sockets[1], &value, 1, 0) == 1, "poller test send");
#else
        require(::write(sockets[1], &value, 1) == 1, "poller test write");
#endif
    }
};

void poller_output_contract()
{
    using pace::poll_event;
    pace::poller poller;
    constexpr poll_event sentinel{9000, false, true, true};
    std::array<poll_event, 4> output;
    output.fill(sentinel);
    require(poller.wait({}, 0) == 0, "empty poll output span");
    require(poller.wait(output, 0) == 0, "empty poll unexpectedly returned an event");
    poller.wake();
    require(poller.wait(output, 1000) == 0, "internal wakeup must not escape as a socket event");
    require(output[0].token == sentinel.token, "empty poll overwrote output");

    std::array<datagram_pair, 3> pairs;
    for (std::size_t i = 0; i < pairs.size(); ++i)
    {
        pairs[i].send();
        poller.update(pairs[i].sockets[0], true, false, 100 + i);
    }
    std::array<unsigned, 3> delivered{};
    std::size_t total = 0;
    while (total < pairs.size())
    {
        output.fill(sentinel);
        const auto count = poller.wait(std::span<poll_event>(output).first(2), 1000);
        require(count > 0 && count <= 2, "poller lost a ready descriptor or exceeded its output span");
        require(
            output[2].token == sentinel.token && output[3].token == sentinel.token,
            "poller wrote beyond the supplied output span"
        );
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& event = output[i];
            require(event.token >= 100 && event.token < 103, "poller returned an unknown token");
            require(event.readable && !event.writable && !event.error, "poller read flags were not fully assigned");
            require(
                ++delivered[static_cast<std::size_t>(event.token - 100)] == 1,
                "descriptor was delivered twice without rearming"
            );
        }
        total += count;
    }
    require(poller.wait(output, 0) == 0, "one-shot delivery must disarm unread descriptors");

    const auto fd = pairs[0].sockets[0];
    poller.update(fd, true, false, 201);
    poller.update(fd, true, false, 202);
    output.fill(sentinel);
    require(
        poller.wait(output, 1000) == 1 && output[0].token == 202 && output[0].readable && !output[0].writable
            && !output[0].error,
        "rearm must preserve the latest token and overwrite all flags"
    );
    poller.update(fd, true, true, 203);
    require(
        poller.wait(output, 1000) == 1 && output[0].token == 203 && output[0].readable && output[0].writable
            && !output[0].error,
        "simultaneous read/write must produce one complete event"
    );
    require(poller.wait(output, 0) == 0, "both directions must be disarmed after delivery");
    poller.update(fd, true, false, 204);
    poller.remove(fd);
    require(poller.wait(output, 0) == 0, "removed descriptor was delivered");
    poller.update(fd, true, false, 205);
    poller.update(fd, false, false, 206);
    require(poller.wait(output, 0) == 0, "empty interest must remove the descriptor");
    for (const auto& pair : pairs)
    {
        poller.remove(pair.sockets[0]);
    }
}

pace::task<void> ready_rearm(pace::io_context& io, pace::native_socket_type fd, unsigned& resumed)
{
    // Both readiness flags are set. Repeatedly reclaim both directions, then
    // each direction independently, leaving the datagram unread throughout.
    co_await io.wait_ready(fd);
    ++resumed;
    co_await io.sleep_for(1ms); // A duplicate queued resume would resume this too early.
    co_await io.wait_ready(fd);
    ++resumed;
    co_await io.wait_readable(fd);
    ++resumed;
    co_await io.wait_writable(fd);
    ++resumed;
    io.stop();
}

pace::task<void> separate_direction(pace::io_context& io, pace::native_socket_type fd, bool writable, unsigned& resumed)
{
    if (writable)
    {
        co_await io.wait_writable(fd);
    }
    else
    {
        co_await io.wait_readable(fd);
    }
    if (++resumed == 2)
    {
        io.stop();
    }
}

pace::task<void> cancelled_ready(pace::io_context& io, pace::native_socket_type fd, unsigned& cancelled)
{
    try
    {
        co_await io.wait_ready(fd);
        require(false, "ready wait was not cancelled");
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::operation_canceled, "ready cancellation error");
        ++cancelled;
    }
    io.stop();
}

pace::task<void> conflict_with_ready(pace::io_context& io, pace::native_socket_type fd, unsigned& rejected)
{
    try
    {
        co_await io.wait_readable(fd);
    }
    catch (const std::logic_error&)
    {
        ++rejected;
    }
    try
    {
        co_await io.wait_writable(fd);
    }
    catch (const std::logic_error&)
    {
        ++rejected;
    }
    try
    {
        co_await io.wait_ready(fd);
    }
    catch (const std::logic_error&)
    {
        ++rejected;
    }
    require(rejected == 3, "ready wait must exclusively occupy both socket directions");
    io.cancel(fd);
}

pace::task<void> cancelled_single_direction(
    pace::io_context& io,
    pace::native_socket_type fd,
    bool writable,
    unsigned& cancelled
)
{
    try
    {
        if (writable)
        {
            co_await io.wait_writable(fd);
        }
        else
        {
            co_await io.wait_readable(fd);
        }
        require(false, "directional wait lost by rejected ready wait");
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::operation_canceled, "directional cancellation error");
        ++cancelled;
    }
    io.stop();
}

pace::task<void> reject_ready_then_cancel(pace::io_context& io, pace::native_socket_type fd, unsigned& rejected)
{
    try
    {
        co_await io.wait_ready(fd);
    }
    catch (const std::logic_error&)
    {
        ++rejected;
    }
    require(rejected == 1, "ready wait must reject either occupied direction");
    io.cancel(fd);
}

pace::task<void> stop_pending_ready(pace::io_context& io)
{
    io.stop();
    co_return;
}

void readiness_union_contract()
{
    {
        pace::io_context io;
        datagram_pair pair;
        pair.send();
        unsigned resumed = 0;
        io.spawn(ready_rearm(io, pair.sockets[0], resumed));
        io.run();
        require(resumed == 4, "ready union must resume once and release both directions for rearm");
    }
    {
        pace::io_context io;
        datagram_pair pair;
        pair.send();
        unsigned resumed = 0;
        io.spawn(separate_direction(io, pair.sockets[0], false, resumed));
        io.spawn(separate_direction(io, pair.sockets[0], true, resumed));
        io.run();
        require(resumed == 2, "independent read/write awaiters must each resume exactly once");
    }
    {
        pace::io_context io;
        datagram_pair pair;
        unsigned cancelled = 0, rejected = 0;
        io.spawn(cancelled_ready(io, pair.sockets[0], cancelled));
        io.spawn(conflict_with_ready(io, pair.sockets[0], rejected));
        io.run();
        require(cancelled == 1 && rejected == 3, "ready cancel must resume once after rejected conflicts");
    }
    for (const bool writable : {false, true})
    {
        pace::io_context io;
        datagram_pair pair;
        unsigned cancelled = 0, rejected = 0;
        io.spawn(cancelled_single_direction(io, pair.sockets[0], writable, cancelled));
        io.spawn(reject_ready_then_cancel(io, pair.sockets[0], rejected));
        io.run();
        require(cancelled == 1 && rejected == 1, "ready conflict must preserve the original awaiter");
    }
    {
        pace::io_context io;
        datagram_pair pair;
        unsigned cancelled = 0;
        io.spawn(cancelled_ready(io, pair.sockets[0], cancelled));
        io.spawn(stop_pending_ready(io));
        io.run();
        require(cancelled == 1, "context stop must cancel a readiness union only once");
    }
}

void invalid_socket_is_rejected()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            std::array waits{
                io.wait_readable(pace::invalid_socket),
                io.wait_writable(pace::invalid_socket),
                io.wait_ready(pace::invalid_socket)
            };
            for (auto& wait : waits)
            {
                try
                {
                    co_await wait;
                    require(false, "invalid socket was accepted");
                }
                catch (const std::system_error& error)
                {
                    require(error.code() == std::errc::bad_file_descriptor, "wrong invalid-socket error");
                }
            }
        }
    );
}

void profiling_contract()
{
#ifdef PACE_ENABLE_PROFILING
    namespace profile = pace::profiling;
    profile::reset();
#ifdef _WIN32
    pace::initialize_sockets();
#endif
    errno = EAGAIN;
#ifdef _WIN32
    ::WSASetLastError(WSAEWOULDBLOCK);
#endif
    {
        profile::scope outer(profile::stage::coroutine_execution);
        require(errno == EAGAIN, "profiling constructor changed errno");
#ifdef _WIN32
        require(::WSAGetLastError() == WSAEWOULDBLOCK, "profiling constructor changed Winsock error");
#endif
        {
            profile::scope child(profile::stage::recv);
            {
                profile::scope grandchild(profile::stage::send);
            }
            child.close();
            child.close();
            require(
                profile::snapshot()[static_cast<std::size_t>(profile::stage::recv)].calls == 1,
                "explicit profiling close must be idempotent"
            );
        }
        errno = EINTR;
#ifdef _WIN32
        ::WSASetLastError(WSAENOTCONN);
#endif
        outer.close();
        require(errno == EINTR, "profiling close changed errno");
#ifdef _WIN32
        require(::WSAGetLastError() == WSAENOTCONN, "profiling close changed Winsock error");
#endif
    }
    const auto values = profile::snapshot();
    const auto outer = values[static_cast<std::size_t>(profile::stage::coroutine_execution)];
    const auto child = values[static_cast<std::size_t>(profile::stage::recv)];
    const auto grandchild = values[static_cast<std::size_t>(profile::stage::send)];
    require(
        outer.calls == 1 && child.calls == 1 && grandchild.calls == 1,
        "scope destruction must not count an explicitly closed scope twice"
    );
    require(
        outer.inclusive_ns == outer.exclusive_ns + child.inclusive_ns
            && child.inclusive_ns == child.exclusive_ns + grandchild.inclusive_ns
            && grandchild.inclusive_ns == grandchild.exclusive_ns,
        "nested profiling must conserve exclusive and inclusive time"
    );
    require(profile::active == nullptr, "profiling scope stack did not unwind");
    bool propagated = false;
    try
    {
        profile::measure(
            profile::stage::accept,
            []
            {
                errno = EINTR;
                throw std::runtime_error("profiled operation failed");
            }
        );
    }
    catch (const std::runtime_error&)
    {
        propagated = true;
    }
    require(propagated && profile::active == nullptr, "profiling must unwind its stack when an operation throws");
    require(
        profile::snapshot()[static_cast<std::size_t>(profile::stage::accept)].calls == 1,
        "throwing profiled operation must be counted once"
    );
    {
        errno = EAGAIN;
#ifdef _WIN32
        ::WSASetLastError(WSAEWOULDBLOCK);
#endif
        {
            profile::preserve_error saved;
            errno = EINTR;
#ifdef _WIN32
            ::WSASetLastError(WSAENOTCONN);
#endif
        }
        require(errno == EAGAIN, "profiling error guard did not restore errno");
#ifdef _WIN32
        require(::WSAGetLastError() == WSAEWOULDBLOCK, "profiling error guard did not restore Winsock error");
#endif
    }
    profile::reset();
#endif
}

pace::task<int> answer()
{
    co_return 42;
}

pace::task<void> fail()
{
    throw std::runtime_error("task failure");
    co_return;
}

pace::task<void> basics(pace::io_context& io, int& steps)
{
    require(pace::io_context::current() == &io, "current context");
    require(co_await answer() == 42, "task value");
    try
    {
        co_await fail();
        require(false, "exception lost");
    }
    catch (const std::runtime_error& e)
    {
        require(std::string_view(e.what()) == "task failure", "wrong exception");
    }
    for (int i = 0; i < 10000; ++i)
    {
        co_await io.yield();
        ++steps;
    }
    const auto start = std::chrono::steady_clock::now();
    co_await io.sleep_for(10ms);
    require(std::chrono::steady_clock::now() - start >= 10ms, "timer fired early");
    io.stop();
}

pace::task<void> wait_for_stop(pace::io_context& io, int& cancelled)
{
    try
    {
        co_await io.sleep_for(24h);
    }
    catch (const std::system_error& e)
    {
        require(e.code() == std::errc::operation_canceled, "timer cancellation");
        ++cancelled;
    }
}

pace::task<void> timer_stop(pace::io_context& io)
{
    co_await io.sleep_for(5ms);
    io.stop();
}

pace::task<void> worker(pace::runtime& rt, std::size_t index, std::atomic<int>& count)
{
    auto& io = rt.context(index);
    auto owner = std::this_thread::get_id();
    for (int i = 0; i < 1000; ++i)
    {
        co_await io.yield();
        require(std::this_thread::get_id() == owner, "task migrated");
        require(pace::io_context::current() == &io, "incorrect reactor");
    }
    if (++count == static_cast<int>(rt.size()))
    {
        rt.stop();
    }
}

pace::task<void> record_runtime_thread(
    pace::runtime& rt,
    std::size_t index,
    std::vector<std::thread::id>& owners,
    std::atomic<std::size_t>& completed
)
{
    owners[index] = std::this_thread::get_id();
    auto& context = rt.context(index);
    co_await context.yield();
    require(
        pace::io_context::current() == &context && owners[index] == std::this_thread::get_id(),
        "runtime context migrated between execution threads"
    );
    if (completed.fetch_add(1) + 1 == rt.size())
    {
        rt.stop();
    }
}

void runtime_thread_modes()
{
    const auto caller = std::this_thread::get_id();
    for (const bool use_caller : {false, true})
    {
        for (const std::size_t count : {1U, 3U})
        {
            pace::runtime rt(count);
            std::vector<std::thread::id> owners(count);
            std::atomic<std::size_t> completed{0};
            for (std::size_t i = 0; i < count; ++i)
            {
                rt.context(i).spawn(record_runtime_thread(rt, i, owners, completed));
            }
            if (use_caller)
            {
                rt.run_on_current_thread();
            }
            else
            {
                rt.run();
            }
            require(completed == count, "runtime did not join every context");
            require(pace::io_context::current() == nullptr, "caller retained a completed runtime context");
            for (std::size_t i = 0; i < count; ++i)
            {
                require(
                    (owners[i] == caller) == (use_caller && i == 0),
                    "runtime assigned a context to the wrong thread mode"
                );
                for (std::size_t other = 0; other < i; ++other)
                {
                    require(owners[i] != owners[other], "runtime contexts must have distinct execution threads");
                }
            }
            bool rejected = false;
            try
            {
                rt.run();
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected, "runtime run must reject reuse after either mode");
            rejected = false;
            try
            {
                rt.run_on_current_thread();
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected, "runtime caller mode must reject reuse after either mode");
        }
    }
}

struct runtime_task_lifetime
{
    unsigned& destroyed;

    ~runtime_task_lifetime()
    {
        ++destroyed;
    }
};

pace::task<void> runtime_waiting_peer(
    pace::io_context& context,
    std::atomic<std::size_t>& started,
    unsigned& cancelled,
    unsigned& destroyed
)
{
    runtime_task_lifetime lifetime{destroyed};
    ++started;
    try
    {
        co_await context.sleep_for(24h);
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::operation_canceled, "runtime peer shutdown error");
        ++cancelled;
    }
}

pace::task<void> runtime_failing_peer(
    pace::runtime& rt,
    std::size_t index,
    const std::atomic<std::size_t>& started,
    unsigned& destroyed
)
{
    runtime_task_lifetime lifetime{destroyed};
    while (started.load() + 1 < rt.size())
    {
        co_await rt.context(index).yield();
    }
    throw std::runtime_error("caller-mode peer failure");
}

void runtime_caller_failures()
{
    for (const std::size_t count : {1U, 3U})
    {
        for (std::size_t failing = 0; failing < count; ++failing)
        {
            pace::runtime rt(count);
            std::atomic<std::size_t> started{0};
            std::vector<unsigned> cancelled(count), destroyed(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                if (i == failing)
                {
                    rt.context(i).spawn(runtime_failing_peer(rt, i, started, destroyed[i]));
                }
                else
                {
                    rt.context(i).spawn(runtime_waiting_peer(rt.context(i), started, cancelled[i], destroyed[i]));
                }
            }
            bool propagated = false;
            try
            {
                rt.run_on_current_thread();
            }
            catch (const std::runtime_error& error)
            {
                propagated = std::string_view(error.what()) == "caller-mode peer failure";
            }
            require(propagated, "caller or worker failure must propagate through caller mode");
            require(pace::io_context::current() == nullptr, "failed caller mode retained its context");
            for (std::size_t i = 0; i < count; ++i)
            {
                require(
                    rt.context(i).stopped() && destroyed[i] == 1,
                    "caller mode must stop, drain and destroy every context task before rethrowing"
                );
                require(cancelled[i] == (i == failing ? 0U : 1U), "runtime failure did not cancel a peer exactly once");
            }
        }
    }
}

void runtime_nested_caller_rejection()
{
    pace::runtime rt(2);
    pace::io_context outer;
    outer.post(
        [&]
        {
            bool rejected = false;
            try
            {
                rt.run_on_current_thread();
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(
                rejected && pace::io_context::current() == &outer,
                "caller mode must reject nesting without replacing the active context"
            );
            outer.stop();
        }
    );
    outer.run();
    std::atomic<int> completed{0};
    for (std::size_t i = 0; i < rt.size(); ++i)
    {
        rt.context(i).post(
            [&]
            {
                if (++completed == 2)
                {
                    rt.stop();
                }
            }
        );
    }
    rt.run_on_current_thread();
    require(completed == 2, "a rejected nested caller attempt must leave the runtime usable");
}

void runtime_concurrent_run_rejection()
{
    pace::runtime rt(1);
    completion_signal started;
    std::exception_ptr failure;
    rt.context(0).post([&] { started.arrive(); });
    std::thread runner(
        [&]
        {
            try
            {
                rt.run_on_current_thread();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }
    );

    struct join_guard
    {
        pace::runtime& rt;
        std::thread& runner;

        ~join_guard()
        {
            rt.stop();
            if (runner.joinable())
            {
                runner.join();
            }
        }
    } cleanup{rt, runner};

    started.wait_for(1);
    for (const bool use_caller : {false, true})
    {
        bool rejected = false;
        try
        {
            if (use_caller)
            {
                rt.run_on_current_thread();
            }
            else
            {
                rt.run();
            }
        }
        catch (const std::logic_error&)
        {
            rejected = true;
        }
        require(rejected && !rt.context(0).stopped(), "concurrent run rejection must not stop the active runtime");
    }
    rt.stop();
    runner.join();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

struct pending_cleanup
{
    pace::io_context* context;
    int* destroyed;
    bool* rejected;

    pending_cleanup(pace::io_context& io, int& count, bool& cancelled)
        : context(&io)
        , destroyed(&count)
        , rejected(&cancelled)
    {
    }

    pending_cleanup(pending_cleanup&& other) noexcept
        : context(std::exchange(other.context, nullptr))
        , destroyed(other.destroyed)
        , rejected(other.rejected)
    {
    }

    ~pending_cleanup()
    {
        if (!context)
        {
            return;
        }
        ++*destroyed;
        try
        {
            context->post([] {});
        }
        catch (const std::system_error& error)
        {
            *rejected = error.code() == std::errc::operation_canceled;
        }
    }
};

pace::task<void> never_started(pending_cleanup cleanup)
{
    (void)cleanup;
    co_return;
}

#if defined(__linux__)
struct owned_eventfd
{
    pace::io_context& context;
    int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    explicit owned_eventfd(pace::io_context& io)
        : context(io)
    {
        require(fd >= 0, "eventfd creation");
    }

    ~owned_eventfd()
    {
        context.cancel(fd);
        ::close(fd);
    }
};

pace::task<void> ready_one_direction(pace::io_context& io, int fd, unsigned& resumed)
{
    co_await io.wait_ready(fd);
    ++resumed;
    io.cancel(fd);
    io.stop();
}

void ready_single_flag_contract()
{
    // An empty eventfd is only writable; a saturated one is only readable.
    // Whichever flag delivers the union, cancellation must not find its other
    // slot still pointing into the already-resumed coroutine.
    for (const auto value : {UINT64_C(0), UINT64_MAX - UINT64_C(1)})
    {
        pace::io_context io;
        owned_eventfd descriptor(io);
        if (value)
        {
            require(::write(descriptor.fd, &value, sizeof(value)) == sizeof(value), "saturate eventfd");
        }
        unsigned resumed = 0;
        io.spawn(ready_one_direction(io, descriptor.fd, resumed));
        io.run();
        require(resumed == 1, "single readiness flag must resume and clear a union once");
    }
}

void persistent_poller_contract()
{
    pace::io_context owner;
    owned_eventfd descriptor(owner);
    pace::poller poller(true, pace::io_backend::epoll);
    std::array<pace::poll_event, 1> events{};
    const std::uint64_t value = 1;
    require(::write(descriptor.fd, &value, sizeof(value)) == sizeof(value), "persistent eventfd write");
    poller.update(descriptor.fd, true, false, 41);
    for (unsigned i = 0; i < 2; ++i)
    {
        require(
            poller.wait(events, 0) == 1 && events[0].token == 41 && events[0].readable,
            "persistent readiness must remain subscribed without rearm"
        );
    }
    poller.update(descriptor.fd, false, true, 42);
    require(
        poller.wait(events, 0) == 1 && events[0].token == 42 && events[0].writable && !events[0].readable,
        "persistent interest change must replace the old direction and token"
    );
    poller.update(descriptor.fd, false, false, 43);
    require(poller.wait(events, 0) == 0, "idle persistent descriptor must be removed");
}

// epoll exposes its registrations in fdinfo. Check the actual kernel subscription between
// waits: a functional read alone would also pass with a DEL/ADD on every round trip.
bool epoll_watches(int fd)
{
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fdinfo"))
    {
        std::ifstream info(entry.path());
        for (std::string line; std::getline(info, line);)
        {
            int target = -1;
            if (std::sscanf(line.c_str(), "tfd: %d", &target) == 1 && target == fd)
            {
                return true;
            }
        }
    }
    return false;
}

pace::task<void> batched_descriptor_reader(
    pace::io_context& io,
    int fd,
    std::size_t index,
    std::size_t total,
    std::size_t& completed
)
{
    co_await io.wait_readable(fd);
    // Leave the descriptor readable while some tasks suspend on a different
    // primitive. Its retained kernel interest must not resume this task twice.
    if (index % 2)
    {
        co_await io.sleep_for(1ms);
    }
    co_await io.wait_readable(fd);
    std::uint64_t value = 0;
    require(
        ::read(fd, &value, sizeof(value)) == sizeof(value) && value == index + 1,
        "batched readiness was lost, duplicated or assigned to another descriptor"
    );
    io.cancel(fd);
    if (++completed == total)
    {
        io.stop();
    }
}

void persistent_reactor_batches()
{
    pace::io_context io;
    // Exceed both the poll event capacity and the bounded ready dispatch batch.
    constexpr std::size_t count = 600;
    std::vector<std::unique_ptr<owned_eventfd>> descriptors;
    std::size_t completed = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        descriptors.push_back(std::make_unique<owned_eventfd>(io));
        const std::uint64_t value = i + 1;
        const int fd = descriptors.back()->fd;
        require(::write(fd, &value, sizeof(value)) == sizeof(value), "batched eventfd write");
        io.spawn(batched_descriptor_reader(io, fd, i, count, completed));
    }
    io.run();
    require(completed == count, "all batched descriptors must complete exactly once");
}

pace::task<void> descriptor_reader(pace::io_context& io, int fd, int& count)
{
    co_await io.wait_readable(fd);
    std::uint64_t value = 0;
    require(::read(fd, &value, sizeof(value)) == sizeof(value) && value == 7, "eventfd readiness result");
    ++count;
    // A delivered descriptor is disarmed, then explicitly rearmed for a new read.
    co_await io.wait_readable(fd);
    require(::read(fd, &value, sizeof(value)) == sizeof(value) && value == 11, "eventfd rearm result");
    ++count;
    io.stop();
}

pace::task<void> descriptor_writer(pace::io_context& io, int fd)
{
    co_await io.sleep_for(1ms);
    std::uint64_t value = 7;
    require(::write(fd, &value, sizeof(value)) == sizeof(value), "first eventfd write");
    co_await io.sleep_for(1ms);
    value = 11;
    require(::write(fd, &value, sizeof(value)) == sizeof(value), "second eventfd write");
}

pace::task<void> cancelled_descriptor_reader(pace::io_context& io, int fd, bool& cancelled)
{
    try
    {
        co_await io.wait_readable(fd);
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled, "descriptor cancellation must reach awaiter");
    io.stop();
}

pace::task<void> cancel_descriptor(pace::io_context& io, int fd)
{
    co_await io.yield();
    io.cancel(fd);
}

pace::task<void> simultaneous_reader(pace::io_context& io, int fd, bool& read)
{
    co_await io.wait_readable(fd);
    std::uint64_t value = 0;
    require(
        ::read(fd, &value, sizeof(value)) == sizeof(value) && value == 19,
        "read after simultaneous write readiness"
    );
    read = true;
    io.stop();
}

pace::task<void> simultaneous_writer(pace::io_context& io, int fd, bool& rejected)
{
    try
    {
        co_await io.wait_readable(fd);
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
    require(rejected, "second pending read must be rejected without removing the first");
    co_await io.wait_writable(fd);
    const std::uint64_t value = 19;
    require(::write(fd, &value, sizeof(value)) == sizeof(value), "write after write readiness");
}
#endif

pace::task<void> entry_background(pace::io_context& io, bool& cancelled)
{
    try
    {
        co_await io.sleep_for(1h);
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
        cancelled = true;
    }
}

pace::task<void> entry_background_failure()
{
    throw std::runtime_error("background failure");
    co_return;
}

pace::task<int> context_free_entry()
{
    co_await pace::sleep_for(1ms);
    co_await pace::yield();
    require(&pace::this_context() == pace::io_context::current(), "current context mismatch");
    co_return 17;
}

void entry_runner_contract()
{
    bool no_context = false;
    try
    {
        (void)pace::sleep_for(1ms);
    }
    catch (const std::logic_error&)
    {
        no_context = true;
    }
    require(no_context, "context-free timer created a hidden event loop");
    require(pace::run(context_free_entry()) == 17, "direct task runner lost result");
    require(pace::run(context_free_entry) == 17, "nullary factory runner lost result");
    require(
        pace::run(
            [value = std::make_unique<int>(23)]() -> pace::task<int>
            {
                co_await pace::yield();
                co_return *value;
            }
        ) == 23,
        "nullary capturing factory lost lifetime"
    );
    const auto caller = std::this_thread::get_id();
    auto result = pace::run(
        [owned = std::make_unique<int>(42), caller](pace::io_context& io) mutable -> pace::task<std::unique_ptr<int>>
        {
            require(
                pace::io_context::current() == &io && std::this_thread::get_id() == caller,
                "entry factory did not execute on caller's reactor"
            );
            co_await io.yield();
            co_return std::move(owned);
        }
    );
    require(result && *result == 42, "entry result or move-only closure lifetime lost");
    bool cancelled = false;
    pace::run(
        [&cancelled](pace::io_context& io) -> pace::task<void>
        {
            io.spawn(entry_background(io, cancelled));
            co_await io.yield(); // Let the background root enter its timer.
        }
    );
    require(cancelled, "entry return failed to drain background cancellation");
    bool nested_called = false;
    pace::run(
        [&](pace::io_context&) -> pace::task<void>
        {
            bool rejected = false;
            try
            {
                pace::run(
                    [&](pace::io_context&) -> pace::task<void>
                    {
                        nested_called = true;
                        co_return;
                    }
                );
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected && !nested_called, "nested run invoked the factory");
            co_return;
        }
    );
    bool failure = false;
    try
    {
        pace::run(
            [](pace::io_context& io) -> pace::task<void>
            {
                co_await io.yield();
                throw std::runtime_error("entry failure");
            }
        );
    }
    catch (const std::runtime_error& error)
    {
        failure = std::string_view(error.what()) == "entry failure";
    }
    require(failure, "entry exception was lost");
    failure = false;
    try
    {
        pace::run([](pace::io_context&) -> pace::task<void> { throw std::runtime_error("factory failure"); });
    }
    catch (const std::runtime_error& error)
    {
        failure = std::string_view(error.what()) == "factory failure";
    }
    require(failure, "synchronous factory exception was lost");
    failure = false;
    try
    {
        pace::run(
            [](pace::io_context& io) -> pace::task<int>
            {
                io.stop();
                co_await io.sleep_for(1ms);
                co_return 1;
            }
        );
    }
    catch (const std::system_error& error)
    {
        failure = error.code() == std::errc::operation_canceled;
    }
    require(failure, "entry cancellation silently returned a missing result");
    failure = false;
    try
    {
        pace::run(
            [](pace::io_context& io) -> pace::task<int>
            {
                io.stop();
                co_await std::suspend_always{};
                co_return 1;
            }
        );
    }
    catch (const std::system_error& error)
    {
        failure = error.code() == std::errc::operation_canceled;
    }
    require(failure, "incomplete entry accessed an absent result");
    failure = false;
    try
    {
        pace::run(
            [](pace::io_context& io) -> pace::task<void>
            {
                io.spawn(entry_background_failure());
                co_await io.sleep_for(1h);
            }
        );
    }
    catch (const std::runtime_error& error)
    {
        failure = std::string_view(error.what()) == "background failure";
    }
    require(failure, "background exception was swallowed by entry shutdown");
    failure = false;
    try
    {
        pace::run([](pace::io_context&) { return pace::task<void>{}; });
    }
    catch (const std::logic_error&)
    {
        failure = true;
    }
    require(failure && pace::io_context::current() == nullptr, "empty entry or current context cleanup");
}

} // namespace

TEST_CASE("descriptor tables stay proportional to their live entries and shrink when emptied")
{
    using table = pace::descriptor_map<std::uint64_t>;
    constexpr auto page = table::page_size;
    table records;
    // Dense numbers, as one context sees on a busy server: all direct.
    for (pace::native_socket_type fd = 3; fd < 3003; ++fd)
    {
        records.slot(fd) = static_cast<std::uint64_t>(fd) + 1;
    }
    require(records.size() == 3000 && records.overflow_size() == 0, "dense descriptors are indexed directly");
    require(records.pages() <= 3003 / page + 1, "dense descriptors fill their pages");
    // Sparse numbers, as one of many contexts sees: pages stay within the budget, the rest is hashed.
    for (pace::native_socket_type fd = 100000; fd < 900000; fd += 997)
    {
        records.slot(fd) = static_cast<std::uint64_t>(fd) + 1;
    }
    require(records.overflow_size() > 0, "sparse descriptors beyond the page budget are hashed");
    require(
        records.pages() * page <= table::page_budget * records.size() + page,
        "allocated pages stay within the budget"
    );
    std::size_t visited = 0;
    records.for_each(
        [&](pace::native_socket_type fd, std::uint64_t value)
        {
            require(value == static_cast<std::uint64_t>(fd) + 1, "each entry is visited with its value");
            ++visited;
        }
    );
    require(visited == records.size(), "every entry is visited once");
    for (pace::native_socket_type fd = 100000; fd < 900000; fd += 997)
    {
        auto* const found = records.find(fd);
        require(found && *found == static_cast<std::uint64_t>(fd) + 1, "sparse entry lookup");
        records.erase(fd);
        require(!records.find(fd), "erased sparse entry");
    }
    require(records.overflow_size() == 0, "the hash part empties");
    for (pace::native_socket_type fd = 3; fd < 3003; ++fd)
    {
        require(records.find(fd) && *records.find(fd) == static_cast<std::uint64_t>(fd) + 1, "dense entry lookup");
        records.erase(fd);
    }
    require(records.size() == 0 && records.pages() == 0, "emptied pages are freed");
    require(!records.find(5) && !records.find(500000), "an empty table finds nothing");
    // A claimed entry that is never filled is released by erase.
    (void)records.slot(7);
    require(records.pages() == 1 && !records.find(7), "an unfilled entry is not found");
    records.erase(7);
    require(records.pages() == 0, "erasing an unfilled entry frees its page");
}

#ifndef _WIN32
TEST_CASE("ready continuations retain FIFO order across ring wrap and overflow")
{
    pace::ready_queue ready;
    const auto parked = []() -> pace::task<void> { co_return; };
    std::vector<pace::task<void>::awaiter> owners;
    for (std::size_t i = 0; i < 197; ++i)
    {
        owners.emplace_back(parked().release());
    }
    for (const auto width : {17U, 64U, 65U, 150U})
    {
        for (std::size_t i = 0; i < width; ++i)
        {
            ready.push_back(owners[i].handle);
        }
        for (std::size_t i = 0; i < 3 * owners.size(); ++i)
        {
            require(ready.front() == owners[i % owners.size()].handle, "FIFO order under a rotating load");
            ready.pop_front();
            ready.push_back(owners[(i + width) % owners.size()].handle);
        }
        require(ready.size() == width, "constant queue depth");
        ready.clear();
        require(ready.empty(), "cleared both ring and overflow");
    }
    for (const auto& owner : owners)
    {
        ready.push_back(owner.handle);
    }
    for (const auto& owner : owners)
    {
        require(ready.front() == owner.handle, "overflow drain order");
        ready.pop_front();
    }
    require(ready.empty(), "fully drained queue");
}

TEST_CASE("System entropy retries interruptions and fills the remainder when getrandom is unavailable")
{
    for (const auto unavailable : {ENOSYS, EPERM})
    {
        std::array<unsigned char, 64> bytes{};
        int calls = 0;
        auto get_random = [&](unsigned char* output, std::size_t, unsigned) -> ssize_t
        {
            ++calls;
            if (calls == 2)
            {
                *output = 42;
                return 1;
            }
            errno = calls == 1 ? EINTR : unavailable;
            return -1;
        };
        pace::random_detail::system_bytes(bytes, get_random);
        CHECK(calls == 3);
        CHECK(bytes.front() == 42);
        CHECK(std::any_of(bytes.begin() + 1, bytes.end(), [](auto byte) { return byte != 0; }));
    }
    std::array<unsigned char, 1> bytes{};
    for (bool eof : {false, true})
    {
        auto fail = [eof](unsigned char*, std::size_t, unsigned)
        {
            errno = EINVAL;
            return eof ? 0 : -1;
        };
        try
        {
            pace::random_detail::system_bytes(bytes, fail);
            FAIL("accepted an entropy source failure");
        }
        catch (const std::system_error& error)
        {
            CHECK(error.code() == std::error_code(eof ? EIO : EINVAL, std::generic_category()));
        }
    }
}
#endif

TEST_CASE("Service lookups stay local across consecutive runs on the same thread")
{
    const auto key = std::make_shared<int>();
    const auto other = std::make_shared<int>();
    for (int run = 0; run < 2; ++run)
    {
        pace::run(
            [&]() -> pace::task<void>
            {
                auto& io = *pace::io_context::current();
                require(!io.find_local_state(key.get()), "unexpected service from previous run");
                const auto first = io.local_state(key, [] { return std::make_shared<int>(); });
                const auto second = io.local_state(other, [] { return std::make_shared<int>(); });
                require(io.find_local_state(key.get()) == first.get(), "first service");
                require(io.find_local_state(key.get()) == first.get(), "repeated lookup");
                require(io.find_local_state(other.get()) == second.get(), "second service");
                require(!io.find_local_state(nullptr), "null service");
                require(io.find_local_state(key.get()) == first.get(), "restored first service");
                co_return;
            }
        );
    }
}

TEST_CASE("pace::run entry points drain background work and restore the current context")
{
    entry_runner_contract();
}

TEST_CASE("profiling scopes preserve error codes and unwind on exceptions")
{
    profiling_contract();
}

#if defined(__APPLE__) || defined(__FreeBSD__)
TEST_CASE("kqueue restores a read subscription after the write filter is rejected")
{
    // A nested kqueue accepts EVFILT_READ but rejects EVFILT_WRITE.
    pace::io_context io(pace::io_backend::kqueue);
    datagram_pair pair;
    const auto fd = ::kqueue();
    REQUIRE(fd >= 0);
    struct kevent watch{};
    EV_SET(&watch, pair.sockets[0], EVFILT_READ, EV_ADD, 0, 0, nullptr);
    REQUIRE(::kevent(fd, &watch, 1, nullptr, 0, nullptr) == 0);
    auto reject_write = [&]() -> pace::task<void>
    {
        try
        {
            co_await io.wait_writable(fd);
            FAIL("nested kqueue accepted a write filter");
        }
        catch (const std::system_error& error)
        {
            CHECK(error.code().category() == std::generic_category());
        }
    };
    bool completed = false;
    auto read = [&]() -> pace::task<void>
    {
        co_await io.wait_readable(fd);
        completed = true;
        io.stop();
    };
    auto retry = [&]() -> pace::task<void>
    {
        pair.send();
        co_await io.wait_readable(fd);
        co_await reject_write();
        co_await read();
    };
    auto add_writer = [&]() -> pace::task<void>
    {
        co_await reject_write();
        pair.send();
    };
    SUBCASE("retry the last successful direction")
    {
        io.spawn(retry());
    }
    SUBCASE("preserve the opposite waiter")
    {
        io.spawn(read());
        io.spawn(add_writer());
    }
    auto timeout = io.call_after(
        2s,
        [&]
        {
            io.cancel(fd);
            io.stop();
        }
    );
    io.run();
    io.release_socket(fd);
    ::close(fd);
    CHECK(completed);
}

TEST_CASE("kqueue retains and replaces level-triggered filters")
{
    datagram_pair pair;
    pace::poller poller(true, pace::io_backend::kqueue);
    REQUIRE(poller.persistent());
    const auto fd = pair.sockets[0];
    std::array<pace::poll_event, 2> events{};
    poller.update(fd, true, true, 41);
    REQUIRE(poller.wait(events, 0) == 1);
    CHECK_FALSE(events[0].readable);
    CHECK(events[0].writable);
    pair.send();
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(poller.wait(events, 0) == 1);
        CHECK(events[0].token == 41);
        CHECK(events[0].readable);
        CHECK(events[0].writable);
    }
    poller.update(fd, true, false, 42);
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(poller.wait(events, 0) == 1);
        CHECK(events[0].token == 42);
        CHECK(events[0].readable);
        CHECK_FALSE(events[0].writable);
    }
    poller.remove(fd);
    CHECK(poller.wait(events, 0) == 0);
}
#endif

TEST_CASE("a task-only loop skips the poll again once its descriptor waits have finished")
{
    // Effective with --profiling=y; otherwise the counters stay at zero.
    pace::io_context io;
    datagram_pair input;
    auto service = [&]() -> pace::task<void>
    {
        input.send();
        co_await io.wait_readable(input.sockets[0]);
        // The descriptor stays known to the context, and registered, after the wait.
        constexpr auto index = static_cast<std::size_t>(pace::profiling::stage::poll_nonblocking);
        const auto before = pace::profiling::snapshot()[index].calls;
        for (int turn = 0; turn < 32; ++turn)
        {
            co_await io.yield();
        }
        CHECK(pace::profiling::snapshot()[index].calls == before);
        io.stop();
    };
    io.spawn(service());
    io.run();
    io.release_socket(input.sockets[0]);
}

TEST_CASE("a short local continuation chain after socket readiness avoids empty polls")
{
    pace::io_context io;
    datagram_pair input;
    auto service = [&]() -> pace::task<void>
    {
        co_await io.wait_readable(input.sockets[0]);
        constexpr auto index = static_cast<std::size_t>(pace::profiling::stage::poll_nonblocking);
        const auto before = pace::profiling::snapshot()[index].calls;
        io.post(
            [&, before]
            {
                io.post(
                    [&, before]
                    {
                        CHECK(pace::profiling::snapshot()[index].calls == before);
                        io.stop();
                    }
                );
            }
        );
        // Leave a real interest armed while the callbacks run.
        try
        {
            co_await io.wait_readable(input.sockets[1]);
            FAIL("the idle socket became readable");
        }
        catch (const std::system_error& error)
        {
            CHECK(error.code() == std::errc::operation_canceled);
        }
    };
    io.spawn(service());
    input.send();
    io.run();
}

TEST_CASE("poller respects its output span and one-shot delivery")
{
    poller_output_contract();
}

TEST_CASE("readiness unions resume once and release both directions")
{
    readiness_union_contract();
}

TEST_CASE("invalid sockets are rejected")
{
    invalid_socket_is_rejected();
}

TEST_CASE("mixed concurrent submissions run once on their own reactor")
{
    mixed_concurrent_submissions(pace::resource_profile::throughput);
    mixed_concurrent_submissions(pace::resource_profile::low_cpu);
}

TEST_CASE("repeated sleep and wake rounds run once each")
{
    repeated_sleep_and_wake(pace::resource_profile::throughput);
    repeated_sleep_and_wake(pace::resource_profile::low_cpu);
}

TEST_CASE("resource profiles override the build default without changing backend selection")
{
    using profile = pace::resource_profile;
    const auto selected = pace::default_resource_profile();
    CHECK(pace::to_string(selected) == PACE_TEST_RESOURCE_PROFILE);
    pace::io_context io;
    CHECK(io.profile() == selected);
    pace::runtime workers(2, {});
    CHECK(workers.context(0).profile() == selected);
    for (const auto value : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        pace::runtime explicit_workers(2, io.backend(), value);
        for (std::size_t i = 0; i < explicit_workers.size(); ++i)
        {
            CHECK(explicit_workers.context(i).profile() == value);
            CHECK(explicit_workers.context(i).backend() == io.backend());
        }
    }
    const auto unknown = static_cast<profile>(-1);
    CHECK_THROWS_AS(pace::io_context(io.backend(), unknown), std::invalid_argument);
    CHECK_THROWS_AS(pace::runtime(1, io.backend(), unknown), std::invalid_argument);
}

TEST_CASE("the worker trims idle frames without a new request and admits another burst")
{
    using promise = pace::detail::promise_base;
    constexpr std::size_t size = 4096;
    constexpr std::size_t expected = pace::frame_pool_enabled ? 8 * size : 0;
    auto burst = []
    {
        std::array<void*, 12> blocks{};
        for (auto& block : blocks)
        {
            block = promise::operator new(size);
        }
        for (auto* block : blocks)
        {
            promise::operator delete(block, size);
        }
    };
    pace::io_context io({}, pace::resource_profile::low_memory);
    void* in_use = nullptr;
    pace::io_context::timer_handle sample;
    io.post(
        [&]
        {
            in_use = promise::operator new(size);
            *static_cast<std::byte*>(in_use) = std::byte{0x61};
            burst();
            CHECK(pace::detail::retained_frame_bytes() == expected);
            sample = io.call_after(
                1500ms,
                [&]
                {
                    CHECK(pace::detail::retained_frame_bytes() == 0);
                    CHECK(*static_cast<std::byte*>(in_use) == std::byte{0x61});
                    burst();
                    CHECK(pace::detail::retained_frame_bytes() == expected);
                    io.stop();
                }
            );
        }
    );
    io.run();
    promise::operator delete(in_use, size);
    CHECK(pace::detail::retained_frame_bytes() == 0);
}

TEST_CASE("a cache drain offers one quiet turn to the worker allocator")
{
    struct cache final : pace::detail::idle_cache
    {
        cache()
            : idle_cache([](idle_cache&) noexcept { return false; })
        {
        }

        using idle_cache::watch;
    } spare;

    static thread_local unsigned releases = 0;
    releases = 0;
    pace::detail::cache_maintenance maintenance{0ms};
    maintenance.set_idle_reclaimer([]() noexcept { ++releases; });
    unsigned checks = 0;
    bool inbox_pending = false;
    auto can_reclaim = [&]() noexcept
    {
        ++checks;
        return !inbox_pending;
    };
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == -1);
    CHECK(releases == 0);
    spare.watch();
    // The sweep finishes on a busy turn. The first quiet turn still reclaims once.
    for (unsigned i = 0; i < 65; ++i)
    {
        CHECK(maintenance.poll_timeout(0, can_reclaim) == 0);
    }
    CHECK(checks == 0);
    CHECK(releases == 0);
    CHECK(maintenance.poll_timeout(200, can_reclaim) == 0);
    CHECK(releases == 1);
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == -1);
    CHECK(checks == 1);
    CHECK(releases == 1);

    // A post racing the sweep takes priority, even with an infinite timeout.
    spare.watch();
    inbox_pending = true;
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == 0);
    CHECK(releases == 1);
    inbox_pending = false;
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == 0);
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == -1);
    CHECK(checks == 3);
    CHECK(releases == 2);

    // A new cache lifetime invalidates the old drain, even if it ends before the next sweep.
    inbox_pending = true;
    spare.watch();
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == 0);
    {
        cache other;
        other.watch();
    }
    CHECK(maintenance.poll_timeout(-1) == -1);
    CHECK(releases == 2);

    spare.watch();
    CHECK(maintenance.poll_timeout(-1, can_reclaim) == 0);
    maintenance.set_idle_reclaimer(nullptr);
    CHECK(maintenance.poll_timeout(-1) == -1);
    maintenance.set_idle_reclaimer([]() noexcept { ++releases; });
    CHECK(maintenance.poll_timeout(-1) == -1);
    CHECK(releases == 2);
}

TEST_CASE("worker cache registration is bounded and can end before or after run")
{
    static thread_local unsigned calls = 0;
    calls = 0;

    struct retained : pace::detail::idle_cache
    {
        std::size_t sweeps = 0;
        bool post_ran_first = false;

        retained()
            : idle_cache(trim)
        {
        }

        using idle_cache::watch;

        static bool trim(idle_cache& base) noexcept
        {
            auto& item = static_cast<retained&>(base);
            if (++item.sweeps == 1)
            {
                return true;
            }
            // Queue a real remote post after the run loop took its inbox snapshot.
            if (auto* io = pace::io_context::current())
            {
                std::thread sender([&item, io] { io->post([&item] { item.post_ran_first = calls == 0; }); });
                sender.join();
            }
            return false;
        }
    };

    retained survivor;
    survivor.watch();
    {
        pace::detail::cache_maintenance caches{0ms};
        std::array<retained, 65> entries;
        survivor.watch();
        {
            retained removed;
            removed.watch();
            for (auto& entry : entries)
            {
                entry.watch();
            }
            CHECK(caches.poll_timeout(-1) == 1);
            CHECK(entries.back().sweeps == 1);
            CHECK(entries.front().sweeps == 0);
        }
        CHECK(caches.poll_timeout(0) == 0);
    }
    pace::io_context io({}, pace::resource_profile::low_memory);
    pace::io_context::timer_handle sample;
    CHECK_THROWS_AS(io.set_idle_reclaimer(nullptr), std::logic_error);
    io.post(
        [&]
        {
            io.set_idle_reclaimer([]() noexcept { calls += 100; });
            io.set_idle_reclaimer([]() noexcept { ++calls; });
            survivor.watch();
            survivor.watch();
            sample = io.call_after(
                1400ms,
                [&]
                {
                    CHECK(survivor.sweeps == 2);
                    CHECK(survivor.post_ran_first);
                    CHECK(calls == 1);
                    io.set_idle_reclaimer(nullptr);
                    survivor.watch();
                    io.stop();
                }
            );
        }
    );
    io.run();
    CHECK(survivor.sweeps == 2);
}

TEST_CASE("each resource profile bounds its own cache and keeps whole QUIC receive slots")
{
    using profile = pace::resource_profile;
    for (const auto value : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        const bool small = value == profile::low_memory;
        const std::size_t slots = value == profile::balanced ? 4 : 8;
        CHECK(pace::detail::limits_for(value).quic_receive_slots == (small ? 2 : slots));
        pace::io_context io({}, value);
        std::size_t retained = 0;
        io.post(
            [&]
            {
                using promise = pace::detail::promise_base;
                std::array<void*, 48> blocks{};
                for (auto& block : blocks)
                {
                    block = promise::operator new(4096);
                }
                for (auto* block : blocks)
                {
                    promise::operator delete(block, 4096);
                }
                retained = pace::detail::retained_frame_bytes();
                io.stop();
            }
        );
        io.run();
        const std::size_t expected = small ? 32 * 1024 : 128 * 1024;
        CHECK(retained == (pace::frame_pool_enabled ? expected : 0));
        CHECK(pace::detail::retained_frame_bytes() == 0);
    }
}

TEST_CASE("low CPU skips busy inbox wakes without losing a post before an indefinite wait")
{
    using profile = pace::resource_profile;
    for (const auto value : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        pace::io_context io({}, value);
        unsigned delivered = 0;
        io.post(
            [&]
            {
                // The loop has drained its inbox. It must see this next burst even without a timer or a socket.
                std::thread worker(
                    [&]
                    {
                        for (unsigned i = 0; i < 512; ++i)
                        {
                            io.post(
                                [&]
                                {
                                    if (++delivered == 512)
                                    {
                                        io.stop();
                                    }
                                }
                            );
                        }
                    }
                );
                worker.join();
            }
        );
        io.run();
        CHECK(delivered == 512);
        CHECK(pace::detail::inbox_wake_count(io) == (value == profile::low_cpu ? 0 : 2));
    }
}

TEST_CASE("due timers make progress while ready work is queued")
{
    timer_fairness_with_ready_work();
}

TEST_CASE("cancellable callback timers fire once in order and release callbacks")
{
    cancellable_callback_timers();
}

TEST_CASE("sleepers cancelled out of order leave surviving timers intact")
{
    cancel_sleepers_out_of_order();
}

TEST_CASE("cancellation batches skip unregistered callbacks")
{
    cancellation_batch_with_unregistration();
}

TEST_CASE("releasing a callback can install another timer or cancellation in its handle")
{
    for (bool assign : {false, true})
    {
        CAPTURE(assign);
        pace::io_context io;
        pace::cancellation_source source;
        pace::io_context::cancellation_handle wait;
        pace::io_context::timer_handle timer;
        io.post(
            [&]
            {
                // The last owner of either capture registers new work from its destructor.
                auto marker = std::make_shared<int>(0);
                auto rearm_wait = std::shared_ptr<void>(
                    nullptr,
                    [&](void*)
                    {
                        ++*marker;
                        wait = io.on_cancel(source.token(), [marker](std::error_code) { ++*marker; });
                    }
                );
                auto rearm_timer = std::shared_ptr<void>(
                    nullptr,
                    [&](void*)
                    {
                        ++*marker;
                        timer = io.call_after(1h, [marker] { ++*marker; });
                    }
                );
                wait = io.on_cancel(source.token(), [saved = std::move(rearm_wait)](std::error_code) {});
                timer = io.call_after(1h, [saved = std::move(rearm_timer)] {});
                if (assign)
                {
                    wait = io.on_cancel(source.token(), [marker](std::error_code) { ++*marker; });
                    timer = io.call_after(1h, [marker] { ++*marker; });
                }
                else
                {
                    wait.cancel();
                    timer.cancel();
                }
                require(*marker == 2, "each original callback must be released once");
                require(marker.use_count() == 3, "a replacement lost its handle during assignment");
                wait.cancel();
                timer.cancel();
                require(marker.use_count() == 1, "replacement callbacks must be cancellable");
                io.stop();
            }
        );
        io.run();
    }
}

TEST_CASE("a late cancellation handle cannot remove a new wait in the same slot")
{
    pace::io_context io;
    pace::cancellation_source first;
    pace::cancellation_source next;
    pace::io_context::cancellation_handle previous;
    pace::io_context::cancellation_handle current;
    std::vector<int> calls;
    auto guard = io.call_after(3s, [&] { io.stop(); });
    io.post(
        [&]
        {
            previous = io.on_cancel(
                first.token(),
                [&](std::error_code)
                {
                    calls.push_back(1);
                    current = io.on_cancel(
                        next.token(),
                        [&](std::error_code reason)
                        {
                            require(reason == std::errc::timed_out, "replacement lost its own reason");
                            calls.push_back(2);
                            io.stop();
                        }
                    );
                    (void)next.request_timeout();
                    // Removing the first callback while the replacement is pending is a no-op.
                    auto stale = std::move(previous);
                    stale.cancel();
                }
            );
            (void)first.request_cancellation();
        }
    );
    io.run();
    require(calls == std::vector<int>{1, 2}, "callback must survive an old registration's destruction");
}

TEST_CASE("shutdown follows registration order across cancellation slot reuse and reentrant removal")
{
    using handle = pace::io_context::cancellation_handle;
    pace::cancellation_source active;
    std::vector<handle> registrations;
    std::vector<unsigned> order;
    std::vector<unsigned> expected;
    {
        pace::io_context io;
        io.post(
            [&]
            {
                const auto add = [&](unsigned number)
                {
                    return io.on_cancel(
                        active.token(),
                        [&, number](std::error_code reason)
                        {
                            require(reason == std::errc::operation_canceled, "wrong shutdown reason");
                            order.push_back(number);
                            if (number == 1)
                            {
                                registrations[3].cancel();
                            }
                        }
                    );
                };
                for (unsigned i = 0; i < 1024; ++i)
                {
                    registrations.push_back(add(i));
                }
                for (unsigned i = 0; i < 1024; i += 2)
                {
                    registrations[i].cancel();
                    if (i + 1 != 3)
                    {
                        expected.push_back(i + 1);
                    }
                }
                auto captured = add(2000);
                auto outer = io.on_cancel(active.token(), [inner = std::move(captured)](std::error_code) {});
                outer.cancel(); // Destroying a callback unregisters a second live node.
                for (unsigned i = 1024; i < 2048; ++i)
                {
                    registrations.push_back(add(i));
                    expected.push_back(i);
                }
                io.stop();
            }
        );
        io.run();
        require(order == expected, "shutdown must skip removed callbacks and preserve enrollment order");
    }
    (void)active.request_cancellation();
    registrations.clear();
    require(order == expected, "handles outliving their context must be inert");
}

TEST_CASE("shutdown preserves pending timeout reasons")
{
    shutdown_preserves_pending_timeout_reasons();
}

TEST_CASE("protocol signals resume each waiter exactly once")
{
    protocol_signals();
}

TEST_CASE("shutdown resumes and destroys each task exactly once")
{
    shutdown_exactly_once();
}

TEST_CASE("runtime thread modes assign distinct execution threads")
{
    runtime_thread_modes();
}

TEST_CASE("runtime caller mode propagates failures and drains every context")
{
    runtime_caller_failures();
}

TEST_CASE("runtime caller mode rejects nesting")
{
    runtime_nested_caller_rejection();
}

TEST_CASE("concurrent runtime run is rejected without stopping the active runtime")
{
    runtime_concurrent_run_rejection();
}

TEST_CASE("task basics and repeated yields")
{
    pace::io_context io;
    int steps = 0;
    io.spawn(basics(io, steps));
    io.run();
    require(steps == 10000, "yield count");
}

TEST_CASE("stop drains all pending timers")
{
    pace::io_context io;
    int cancelled = 0;
    for (int i = 0; i < 100; ++i)
    {
        io.spawn(wait_for_stop(io, cancelled));
    }
    io.spawn(timer_stop(io));
    io.run();
    require(cancelled == 100, "all timers drain");
}

TEST_CASE("detached task failure reaches run")
{
    pace::io_context io;
    io.spawn(fail());
    CHECK_THROWS_AS(io.run(), std::runtime_error);
}

TEST_CASE("cross-thread posts are not lost")
{
    pace::io_context io;
    std::atomic<int> count{0};
    std::thread runner([&] { io.run(); });
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i)
    {
        producers.emplace_back(
            [&]
            {
                for (int n = 0; n < 2500; ++n)
                {
                    io.post(
                        [&]
                        {
                            if (++count == 10000)
                            {
                                io.stop();
                            }
                        }
                    );
                }
            }
        );
    }
    for (auto& producer : producers)
    {
        producer.join();
    }
    runner.join();
    require(count == 10000, "cross-thread posts lost");
}

TEST_CASE("runtime workers all complete")
{
    pace::runtime rt(4);
    std::atomic<int> count{0};
    for (std::size_t i = 0; i < rt.size(); ++i)
    {
        rt.context(i).spawn(worker(rt, i, count));
    }
    rt.run();
    require(count == 4, "worker completion");
}

TEST_CASE("runtime worker failure stops peers")
{
    pace::runtime rt(2);
    int cancelled = 0;
    rt.context(0).spawn(wait_for_stop(rt.context(0), cancelled));
    rt.context(1).spawn(fail());
    CHECK_THROWS_AS(rt.run(), std::runtime_error);
    require(cancelled == 1, "worker failure stops peers");
}

TEST_CASE("stopped context rejects post and a second run")
{
    pace::io_context io;
    io.stop();
    io.run();
    CHECK_THROWS_AS(io.post([] {}), std::system_error);
    CHECK_THROWS_AS(io.run(), std::logic_error);
}

TEST_CASE("queued task cleanup runs before context internals are destroyed")
{
    int destroyed = 0;
    bool rejected = false;
    {
        pace::io_context io;
        io.spawn(never_started(pending_cleanup(io, destroyed, rejected)));
    }
    require(destroyed == 1 && rejected, "queued task cleanup must run before context internals are destroyed");
}

TEST_CASE("extreme sleep durations saturate safely")
{
    pace::io_context io;
    const auto positive = io.sleep_for(std::chrono::hours::max());
    const auto negative = io.sleep_for(std::chrono::hours::min());
    require(positive.deadline > std::chrono::steady_clock::now() + 24h, "large duration must saturate safely");
    require(negative.deadline <= std::chrono::steady_clock::now(), "negative duration must be ready immediately");
}

#if defined(__linux__)
TEST_CASE("a single readiness flag resumes and clears a union once")
{
    ready_single_flag_contract();
}

TEST_CASE("persistent poller subscriptions survive without rearm")
{
    persistent_poller_contract();
}

TEST_CASE("epoll retains drained reads and removes unclaimed readiness")
{
    pace::io_context io(pace::io_backend::epoll);
    owned_eventfd descriptor(io);
    auto check = [&]() -> pace::task<void>
    {
        std::uint64_t value = 1;
        require(::write(descriptor.fd, &value, sizeof(value)) == sizeof(value), "prime eventfd");
        co_await io.wait_readable(descriptor.fd);
        require(::read(descriptor.fd, &value, sizeof(value)) == sizeof(value), "drain eventfd");
        co_await io.sleep_for(5ms);
        CHECK(epoll_watches(descriptor.fd));

        require(::write(descriptor.fd, &value, sizeof(value)) == sizeof(value), "signal idle eventfd");
        co_await io.sleep_for(5ms);
        CHECK_FALSE(epoll_watches(descriptor.fd));
        co_await io.wait_readable(descriptor.fd);
        CHECK(::read(descriptor.fd, &value, sizeof(value)) == sizeof(value));
        io.stop();
    };
    io.spawn(check());
    io.run();
}

TEST_CASE("persistent reactor batches complete every descriptor once")
{
    persistent_reactor_batches();
}

TEST_CASE("descriptor readiness rearms")
{
    pace::io_context io;
    owned_eventfd descriptor(io);
    int count = 0;
    io.spawn(descriptor_reader(io, descriptor.fd, count));
    io.spawn(descriptor_writer(io, descriptor.fd));
    io.run();
    require(count == 2, "descriptor readiness and rearm");
}

TEST_CASE("descriptor cancellation reaches the awaiter")
{
    pace::io_context io;
    owned_eventfd descriptor(io);
    bool cancelled = false;
    io.spawn(cancelled_descriptor_reader(io, descriptor.fd, cancelled));
    io.spawn(cancel_descriptor(io, descriptor.fd));
    io.run();
    require(cancelled, "descriptor cancel result");
}

TEST_CASE("simultaneous read and write readiness preserve both directions")
{
    pace::io_context io;
    owned_eventfd descriptor(io);
    bool read = false, rejected = false;
    io.spawn(simultaneous_reader(io, descriptor.fd, read));
    io.spawn(simultaneous_writer(io, descriptor.fd, rejected));
    io.run();
    require(read && rejected, "simultaneous read/write readiness must preserve both directions");
}
#endif

TEST_CASE("posted, timer and cancellation callbacks own move-only captures")
{
    pace::io_context io;
    pace::cancellation_source source;
    unsigned seen = 0;
    pace::io_context::cancellation_handle token;
    pace::io_context::timer_handle timeout;
    io.post(
        [&, owned = std::make_unique<unsigned>(1)]
        {
            seen += *owned;
            token = io.on_cancel(
                source.token(),
                [owned = std::make_unique<unsigned>(4), &seen, &io](std::error_code e)
                {
                    require(e == std::errc::operation_canceled, "move-only cancellation reason");
                    seen += *owned;
                    io.stop();
                }
            );
            timeout = io.call_after(
                1ms,
                [owned = std::make_unique<unsigned>(2), &seen, &source]
                {
                    seen += *owned;
                    source.request_cancellation();
                }
            );
        }
    );
    io.run();
    CHECK(seen == 7);
}

TEST_CASE("unique_function preserves inline and over-aligned callables across moves")
{
    static_assert(!std::copy_constructible<pace::unique_function<int()>>);

    struct alignas(64) large
    {
        int n = 42;

        int operator()()
        {
            return n++;
        }
    };

    pace::unique_function<int()> held = large{};
    auto moved = std::move(held);
    CHECK_FALSE(held);
    CHECK_THROWS_AS(held(), std::bad_function_call);
    CHECK(moved() == 42);
    held = [n = std::make_unique<int>(7)] { return *n; };
    moved = std::move(held);
    CHECK(moved() == 7);
    int (*empty)() = nullptr;
    moved = empty;
    CHECK_FALSE(moved);
}

TEST_CASE("frame cache uses the same quarter classes on and off the reactor")
{
    using promise = pace::detail::promise_base;
    constexpr auto alignment = std::align_val_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__};
    for (const auto& [size, capacity] : {
             std::pair<std::size_t, std::size_t>{1, 32},
             {32, 32},
             {33, 40},
             {63, 64},
             {65, 80},
             {128, 128},
             {129, 160},
             {192, 192},
             {193, 224},
             {257, 320},
             {513, 640},
             {1025, 1280},
             {1536, 1536},
             {1537, 1792},
             {2049, 2560},
             {3073, 3584},
             {4096, 4096},
             {4097, 0},
         })
    {
        pace::io_context io;
        auto* frame = promise::operator new(size);
        io.post(
            [&]
            {
                const auto initial = pace::detail::retained_frame_bytes();
                promise::operator delete(frame, size);
                CHECK(pace::detail::retained_frame_bytes() == initial + (pace::frame_pool_enabled ? capacity : 0));
                if (capacity)
                {
                    auto* reused = promise::operator new(capacity, alignment);
                    if constexpr (pace::frame_pool_enabled)
                    {
                        CHECK(reused == frame);
                    }
                    std::fill_n(static_cast<std::byte*>(reused), capacity, std::byte{0x55});
                    CHECK(pace::detail::retained_frame_bytes() == initial);
                    promise::operator delete(reused, capacity, alignment);
                }
                io.stop();
            }
        );
        io.run();
    }
}

TEST_CASE("reactor allocations respect alignment and weak owners that outlive the reactor")
{
    struct alignas(128) aligned_node
    {
        int value = 42;
    };

    std::weak_ptr<int> observer;
    std::shared_ptr<aligned_node> escaped;
    pace::io_context io;
    io.post(
        [&]
        {
            auto first = std::allocate_shared<int>(pace::reactor_allocator<int>{}, 1);
            observer = first;
            first.reset();
            auto next = std::allocate_shared<int>(pace::reactor_allocator<int>{}, 2);
            CHECK(observer.expired());
            CHECK(*next == 2);
            escaped = std::allocate_shared<aligned_node>(pace::reactor_allocator<aligned_node>{});
            CHECK(reinterpret_cast<std::uintptr_t>(escaped.get()) % alignof(aligned_node) == 0);
            pace::reactor_allocator<int> numbers;
            auto* array = numbers.allocate(16);
            std::fill_n(array, 16, 42);
            CHECK(array[15] == 42);
            numbers.deallocate(array, 16);
            io.stop();
        }
    );
    io.run();
    CHECK(escaped->value == 42);
    std::thread release(
        [&]
        {
            observer.reset();
            escaped.reset();
        }
    );
    release.join();
}

#if defined(PACE_TEST_ALIGNED_COROUTINES)
namespace
{
struct alignas(128) aligned_task_result
{
    int value;
};

bool is_aligned(const void* object)
{
    // Observe the actual address even when the compiler assumes the object's alignment.
    const volatile auto address = reinterpret_cast<std::uintptr_t>(object);
    return address % alignof(aligned_task_result) == 0;
}

[[clang::noinline]] pace::task<void> task_with_aligned_local()
{
    alignas(128) int local = 42;
    CHECK(is_aligned(&local));
    co_await std::suspend_always{};
    CHECK(is_aligned(&local));
    CHECK(local == 42);
}

[[clang::noinline]] pace::task<aligned_task_result> make_aligned_result()
{
    co_return aligned_task_result{42};
}
} // namespace

TEST_CASE("task frames preserve extended alignment for a suspended local and a stored result")
{
    auto local = task_with_aligned_local().operator co_await();
    CHECK(is_aligned(local.handle.address()));
    local.handle.resume();
    REQUIRE_FALSE(local.await_ready());
    local.handle.resume();
    REQUIRE(local.await_ready());
    local.await_resume();

    auto result = make_aligned_result().operator co_await();
    REQUIRE(is_aligned(result.handle.address()));
    result.handle.resume();
    REQUIRE(result.await_ready());
    const auto& stored = result.handle.promise().value;
    REQUIRE(stored.has_value());
    CHECK(is_aligned(&*stored));
    CHECK(result.await_resume().value == 42);
}
#endif

TEST_CASE("inline roots start on their owning reactor and survive suspension")
{
    pace::io_context io;
    std::vector<int> order;
    const auto child = [&]() -> pace::task<void>
    {
        order.push_back(1);
        co_await io.yield();
        order.push_back(3);
        io.stop();
    };
    CHECK_THROWS_AS(pace::scheduler_access::start_inline(io, child()), std::logic_error);
    io.post(
        [&]
        {
            pace::scheduler_access::start_inline(io, child());
            order.push_back(2);
        }
    );
    io.run();
    CHECK(order == std::vector<int>{1, 2, 3});
}

TEST_CASE("reaping mixed roots preserves nested continuations and releases every frame")
{
    pace::io_context io;
    const auto lifetime = std::make_shared<std::size_t>(0);
    constexpr std::size_t count = 513;
    std::array<unsigned, count> visits{};

    struct last_error
    {
    };

    const auto value = [&](std::size_t i) -> pace::task<std::size_t>
    {
        if (i % 2)
        {
            co_await io.yield();
        }
        co_return i;
    };
    const auto child = [&](std::size_t i) -> pace::task<void>
    {
        const auto id = co_await value(i);
        ++visits.at(id);
    };
    const auto root = [&](std::shared_ptr<std::size_t> held, std::size_t i) -> pace::task<void>
    {
        co_await child(i);
        if (++*held == count)
        {
            throw last_error{};
        }
    };
    for (std::size_t i = 0; i < count; ++i)
    {
        io.spawn(root(lifetime, i));
    }
    CHECK_THROWS_AS(io.run(), last_error);
    CHECK(*lifetime == count);
    CHECK(lifetime.use_count() == 1);
    CHECK(std::ranges::all_of(visits, [](unsigned n) { return n == 1; }));
}
