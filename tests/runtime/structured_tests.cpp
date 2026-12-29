#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <atomic>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
using namespace std::chrono_literals;

using pace::test::require;

struct destroyed
{
    int& count;

    ~destroyed()
    {
        ++count;
    }
};

pace::task<int> delayed(int n)
{
    co_await pace::sleep_for(2ms);
    co_return n;
}

pace::task<void> tests()
{
    auto& io = pace::this_context();
    int finished = 0;
    auto value = co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<int>
        {
            auto a = group.spawn(delayed(3));
            auto b = group.spawn(
                [&]() -> pace::task<int>
                {
                    destroyed done{finished};
                    co_await pace::sleep_for(4ms);
                    co_return 4;
                }
            );
            co_return (co_await std::move(a)) + (co_await std::move(b));
        }
    );
    require(value == 7 && finished == 1, "owned group results and joining");
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    co_await pace::sleep_for(2ms);
                    ++finished;
                }
            );
            co_return;
        }
    );
    require(finished == 2, "ignored handle must still join");
    bool failed = false;
    try
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        destroyed done{finished};
                        co_await pace::sleep_for(1h);
                    }
                );
                (void)group.spawn(
                    []() -> pace::task<void>
                    {
                        co_await pace::yield();
                        throw std::runtime_error("child failure");
                    }
                );
                co_return;
            }
        );
    }
    catch (const std::runtime_error& e)
    {
        failed = std::string(e.what()) == "child failure";
    }
    require(failed && finished == 3 && !io.stopped(), "failure cancels and drains siblings without stopping loop");
    failed = false;
    try
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        destroyed done{finished};
                        co_await pace::sleep_for(1h);
                    }
                );
                co_await pace::yield();
                throw std::runtime_error("body failure");
            }
        );
    }
    catch (const std::runtime_error& e)
    {
        failed = std::string(e.what()) == "body failure";
    }
    require(failed && finished == 4, "body failure joins started children");
    bool expired = false;
    try
    {
        co_await pace::with_deadline(
            pace::deadline::after(10ms),
            [&]() -> pace::task<void>
            {
                co_await pace::with_deadline(
                    pace::deadline::after(1h),
                    []() -> pace::task<void> { co_await pace::sleep_for(1h); }
                );
            }
        );
    }
    catch (const std::system_error& e)
    {
        expired = e.code() == std::errc::timed_out;
    }
    require(expired && !io.stopped(), "nested deadlines may only shorten");
    pace::cancellation_source source;
    std::thread cancel(
        [source]
        {
            std::this_thread::sleep_for(10ms);
            source.request_cancellation();
        }
    );
    bool cancelled = false;
    try
    {
        co_await pace::with_cancellation(source.token(), []() -> pace::task<void> { co_await pace::sleep_for(1h); });
    }
    catch (const std::system_error& e)
    {
        cancelled = e.code() == std::errc::operation_canceled;
    }
    cancel.join();
    require(cancelled && !io.stopped(), "cross-thread local cancellation");
    int cleanup = 0;
    try
    {
        co_await pace::with_deadline(
            pace::deadline::after(5ms),
            [&]() -> pace::task<void>
            {
                try
                {
                    co_await pace::sleep_for(1h);
                }
                catch (const std::system_error&)
                {
                }
                co_await pace::shield(
                    pace::with_deadline(
                        pace::deadline::after(1s),
                        [&]() -> pace::task<void>
                        {
                            co_await pace::sleep_for(1ms);
                            ++cleanup;
                        }
                    )
                );
            }
        );
    }
    catch (const std::system_error&)
    {
    }
    require(cleanup == 1, "shielded bounded cleanup");
    // Two independent local operations on one loop: a deadline cancels only one.
    auto receiver = pace::udp::bind({"127.0.0.1", 0});
    auto sender = pace::udp::open();
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto timed = group.spawn(
                [&]() -> pace::task<void>
                {
                    bool timeout = false;
                    try
                    {
                        (void)co_await pace::with_deadline(pace::deadline::after(5ms), receiver.receive());
                    }
                    catch (const std::system_error& e)
                    {
                        timeout = e.code() == std::errc::timed_out;
                    }
                    require(timeout, "UDP local timeout");
                    auto packet = co_await receiver.receive();
                    require(
                        pace::as_string_view(packet.data) == "still alive",
                        "cancelled UDP socket remains reusable"
                    );
                }
            );
            auto send = group.spawn(
                [&]() -> pace::task<void>
                {
                    co_await pace::sleep_for(15ms);
                    co_await sender.send(pace::as_bytes("still alive"), receiver.local_endpoint());
                }
            );
            co_await std::move(timed);
            co_await std::move(send);
        }
    );
    // The body may fail while children borrow data owned by the group itself.
    std::weak_ptr<int> lifetime;
    try
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto& storage = group.own(std::make_shared<int>(42));
                lifetime = storage;
                (void)group.spawn(
                    [&storage]() -> pace::task<void>
                    {
                        try
                        {
                            co_await pace::sleep_for(1h);
                        }
                        catch (const std::system_error&)
                        {
                            require(*storage == 42, "scope storage died during cancellation");
                        }
                    }
                );
                co_await pace::yield();
                throw std::runtime_error("scope body");
            }
        );
    }
    catch (const std::runtime_error&)
    {
    }
    require(lifetime.expired(), "scope storage outlived join");
    // Nested groups drain all descendants on outer deadline expiry.
    int descendants = 0;
    try
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(10ms)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        destroyed outer{descendants};
                        co_await pace::with_task_group(
                            [&](pace::task_group& nested) -> pace::task<void>
                            {
                                (void)nested.spawn(
                                    [&]() -> pace::task<void>
                                    {
                                        destroyed inner{descendants};
                                        co_await pace::sleep_for(1h);
                                    }
                                );
                                co_return;
                            }
                        );
                    }
                );
                co_return;
            }
        );
    }
    catch (const std::system_error& e)
    {
        require(e.code() == std::errc::timed_out, "nested group timeout reason");
    }
    require(descendants == 2, "nested group did not join descendants");
#ifdef PACE_HAS_DNS
    // Cancel a blackholed DNS query without shutting down the context.
    auto blackhole = pace::udp::bind({"127.0.0.1", 0});
    pace::dns::resolver_options options;
    options.servers = {"127.0.0.1:" + std::to_string(blackhole.local_endpoint().port)};
    pace::dns::resolver resolver(io, options);
    expired = false;
    try
    {
        (void)co_await pace::with_deadline(pace::deadline::after(10ms), resolver.resolve("pace.invalid"));
    }
    catch (const std::system_error& e)
    {
        expired = e.code() == std::errc::timed_out;
    }
    require(expired && !io.stopped(), "DNS local cancellation");
    require(
        !(co_await resolver.resolve("127.0.0.1")).addresses.empty(),
        "DNS resolver not reusable after cancellation"
    );
#endif
    // A child incorrectly joining its own group must not let a body exit
    // destroy that group's borrowed resources before cancellation drains it.
    int joined_child = 0;
    bool join_rejected = false;
    try
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        destroyed done{joined_child};
                        co_await group.join();
                    }
                );
                co_await pace::yield();
            }
        );
    }
    catch (const std::logic_error&)
    {
        join_rejected = true;
    }
    require(join_rejected && joined_child == 1, "overlapping join escaped without draining child");
    // Reject new children after explicit join, and complete cancelled-before-start work without invoking it.
    co_await pace::with_task_group(
        [](pace::task_group& group) -> pace::task<void>
        {
            co_await group.join();
            bool closed = false;
            try
            {
                (void)group.spawn(delayed(1));
            }
            catch (const std::logic_error&)
            {
                closed = true;
            }
            require(closed, "closed group accepts child");
        }
    );
    bool started = false;
    source.request_cancellation();
    try
    {
        co_await pace::with_cancellation(
            source.token(),
            [&]() -> pace::task<void>
            {
                started = true;
                co_return;
            }
        );
    }
    catch (const std::system_error&)
    {
    }
    require(!started, "pre-cancelled task ran");
}

bool cancelled(const std::system_error& error)
{
    return error.code() == std::errc::operation_canceled;
}

pace::task<void> local_cancel_tests()
{
    // First child to finish cancels the rest: the scope returns the body's value instead of throwing.
    auto winner = co_await pace::with_task_group(
        [](pace::task_group& group) -> pace::task<int>
        {
            auto& result = group.own(0);
            auto racer = [&group, &result](int id, std::chrono::milliseconds delay) -> pace::task<void>
            {
                co_await pace::sleep_for(delay);
                result = id;
                group.cancel();
            };
            (void)group.spawn([racer] { return racer(1, 1ms); });
            (void)group.spawn([racer] { return racer(2, 1h); });
            try
            {
                co_await group.join();
            }
            catch (const std::system_error& error)
            {
                require(cancelled(error), "join reports the group's cancellation");
            }
            co_return result;
        }
    );
    require(winner == 1, "the group's own cancellation hid the body's value");

    // A void body that left its children running: they are cancelled and the scope returns normally.
    bool slow_cancelled = false;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&group]() -> pace::task<void>
                {
                    co_await pace::sleep_for(1ms);
                    group.cancel();
                }
            );
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    try
                    {
                        co_await pace::sleep_for(1h);
                    }
                    catch (const std::system_error& error)
                    {
                        slow_cancelled = cancelled(error);
                        throw;
                    }
                }
            );
            co_return;
        }
    );
    require(slow_cancelled, "the group's cancellation did not reach a running child");

    // A value-returning body that produced nothing still reports the cancellation.
    bool no_value = false;
    try
    {
        (void)co_await pace::with_task_group(
            [](pace::task_group& group) -> pace::task<int>
            {
                group.cancel();
                co_await pace::sleep_for(1h);
                co_return 1;
            }
        );
    }
    catch (const std::system_error& error)
    {
        no_value = cancelled(error);
    }
    require(no_value, "a cancelled body without a value returned one");

    // Another exception from a child still wins over the group's own cancellation.
    bool real_failure = false;
    try
    {
        co_await pace::with_task_group(
            [](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    []() -> pace::task<void>
                    {
                        try
                        {
                            co_await pace::sleep_for(1h);
                        }
                        catch (const std::system_error&)
                        {
                            throw std::runtime_error("cleanup failure");
                        }
                    }
                );
                co_await pace::sleep_for(1ms);
                group.cancel();
            }
        );
    }
    catch (const std::runtime_error& error)
    {
        real_failure = std::string(error.what()) == "cleanup failure";
    }
    require(real_failure, "a failure was hidden by the group's own cancellation");

    // Cancellation of the enclosing operation still propagates out of the scope.
    pace::cancellation_source outer;
    bool outer_propagated = false;
    try
    {
        co_await pace::with_cancellation(
            outer.token(),
            pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    group.cancel();
                    outer.request_cancellation();
                    co_return;
                }
            )
        );
    }
    catch (const std::system_error& error)
    {
        outer_propagated = cancelled(error);
    }
    require(outer_propagated, "enclosing cancellation was swallowed by the group");

    // join() on an already-cancelled group throws but still closes the group.
    co_await pace::with_task_group(
        [](pace::task_group& group) -> pace::task<void>
        {
            group.cancel();
            try
            {
                co_await group.join();
            }
            catch (const std::system_error& error)
            {
                require(cancelled(error), "join on a cancelled group reports the cancellation");
            }
            bool closed = false;
            try
            {
                (void)group.spawn(delayed(1));
            }
            catch (const std::logic_error&)
            {
                closed = true;
            }
            require(closed, "join on a cancelled group left it open");
        }
    );
}

void shutdown_tests()
{
    pace::io_context io;
    int drained = 0;
    bool boundary_finished = false;
    auto root = [&]() -> pace::task<void>
    {
        try
        {
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            destroyed done{drained};
                            co_await pace::sleep_for(1h);
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            destroyed done{drained};
                            co_await pace::yield();
                            io.stop();
                        }
                    );
                    co_return;
                }
            );
        }
        catch (const std::system_error& e)
        {
            require(e.code() == std::errc::operation_canceled, "context stop reason");
        }
        boundary_finished = true;
        require(drained == 2, "context stop escaped before joining children");
    };
    io.spawn(root());
    io.run();
    require(boundary_finished, "context stop skipped structured boundary");
}

void cancellation_callback_tests()
{
    pace::io_context io;
    pace::cancellation_source source;
    int callbacks = 0;
    auto root = [&]() -> pace::task<void>
    {
        auto first = io.on_cancel(
            source.token(),
            [&](std::error_code)
            {
                ++callbacks;
                throw std::runtime_error("cancellation callback failure");
            }
        );
        auto second = io.on_cancel(source.token(), [&](std::error_code) { ++callbacks; });
        source.request_cancellation();
        try
        {
            co_await io.sleep_for(1h);
        }
        catch (const std::system_error&)
        {
        }
    };
    io.spawn(root());
    bool failed = false;
    try
    {
        io.run();
    }
    catch (const std::runtime_error& e)
    {
        failed = std::string(e.what()) == "cancellation callback failure";
    }
    require(failed && callbacks == 2, "callback exception skipped remaining cancellation or draining");
    pace::io_context stopped;
    auto after_stop = [&]() -> pace::task<void>
    {
        pace::cancellation_source live;
        stopped.stop();
        bool rejected = false;
        try
        {
            auto late = stopped.on_cancel(live.token(), [](std::error_code) {});
        }
        catch (const std::system_error& e)
        {
            rejected = e.code() == std::errc::operation_canceled;
        }
        require(rejected, "custom wait registered after stop could hang");
        co_return;
    };
    stopped.spawn(after_stop());
    stopped.run();
}

#ifndef _WIN32
void directional_cancel_tests()
{
    pace::io_context io;
    int sockets[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");

    struct cleanup
    {
        pace::io_context& io;
        int* sockets;

        ~cleanup()
        {
            for (int i = 0; i < 2; ++i)
            {
                io.cancel(sockets[i]);
                ::close(sockets[i]);
            }
        }
    } owner{io, sockets};

    for (int fd : sockets)
    {
        require(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) == 0, "nonblocking pair");
    }
    std::array<char, 4096> bytes{};
    while (::send(sockets[0], bytes.data(), bytes.size(), 0) > 0)
    {
    }
    require(errno == EAGAIN || errno == EWOULDBLOCK, "saturate writer");
    bool read_cancelled = false, write_finished = false;
    pace::cancellation_source source;
    auto root = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(2s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        try
                        {
                            co_await pace::with_cancellation(
                                source.token(),
                                [&]() -> pace::task<void> { co_await io.wait_readable(sockets[0]); }
                            );
                        }
                        catch (const std::system_error& e)
                        {
                            read_cancelled = e.code() == std::errc::operation_canceled;
                        }
                    }
                );
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        co_await io.wait_writable(sockets[0]);
                        write_finished = true;
                    }
                );
                co_await pace::sleep_for(2ms);
                source.request_cancellation();
                co_await pace::sleep_for(2ms);
                require(read_cancelled && !write_finished, "read cancellation affected opposite direction");
                while (::recv(sockets[1], bytes.data(), bytes.size(), 0) > 0)
                {
                }
                co_await group.join();
                require(write_finished, "opposite direction lost readiness after local cancellation");
            }
        );
        io.stop();
    };
    io.spawn(root());
    io.run();
}
#endif

void subscription_races()
{
    for (int i = 0; i < 100; ++i)
    {
        pace::cancellation_source source;
        std::atomic<unsigned> invoked{0};
        auto registration = std::make_unique<pace::cancellation_registration>(source.token(), [&] { ++invoked; });
        std::thread request([source] { source.request_cancellation(); });
        registration.reset(); // Must synchronize with or suppress the concurrent notification.
        const auto after_removal = invoked.load();
        request.join();
        require(invoked.load() == after_removal && invoked <= 1, "notification outlived subscription");
    }
    pace::cancellation_source source;
    std::unique_ptr<pace::cancellation_registration> registration;
    registration = std::make_unique<pace::cancellation_registration>(source.token(), [&] { registration.reset(); });
    source.request_cancellation();
    require(!registration, "self-unregistration failed");
    pace::cancellation_source a, b;
    a.link(b.token());
    b.link(a.token());
    a.request_cancellation();
    require(b.token().cancelled(), "cyclic link propagation failed");
}

TEST_CASE("cancellation subscriptions handle concurrent removal, self-unregistration and cyclic links")
{
    subscription_races();
}

TEST_CASE("inherited cancellation tokens outlive suspended tasks and their sources")
{
    const auto outer_limit = pace::deadline::after(2h);
    const auto inner_limit = pace::deadline::after(1h);
    pace::cancellation_token inherited;
    pace::cancellation_token nested;
    pace::cancellation_token shielded;
    const auto read_token = []() -> pace::task<pace::cancellation_token>
    {
        co_await pace::yield();
        co_return co_await pace::this_task::cancellation();
    };
    const auto save_token = [&](pace::cancellation_token& saved) -> pace::task<void>
    {
        co_await pace::yield();
        saved = co_await read_token();
    };
    {
        pace::cancellation_source outer(outer_limit);
        bool resumed_after_shield = false;
        const auto parent = [&]() -> pace::task<void>
        {
            co_await save_token(inherited);
            pace::cancellation_source inner(inner_limit);
            const auto child = [&]() -> pace::task<void>
            {
                co_await save_token(nested);
                inner.request_timeout();
            };
            const auto timeout = co_await pace::as_result(pace::with_cancellation(inner.token(), child));
            require(timeout.error() == std::errc::timed_out, "nested timeout was lost");
            const auto restored = co_await read_token();
            require(!restored.cancelled() && restored.expires().time() == outer_limit.time(), "child changed parent");

            outer.request_cancellation();
            shielded = co_await pace::shield(read_token());
            const auto current = co_await pace::this_task::cancellation();
            require(current.error() == std::errc::operation_canceled, "shield cleared parent cancellation");
            resumed_after_shield = true;
        };
        const auto outcome = pace::run(pace::as_result(pace::with_cancellation(outer.token(), parent)));
        CHECK(resumed_after_shield);
        CHECK(outcome.error() == std::errc::operation_canceled);
    }
    // Only the tokens copied out of the tasks survive the context and both sources.
    CHECK(inherited.expires().time() == outer_limit.time());
    CHECK(inherited.error() == std::errc::operation_canceled);
    CHECK(nested.expires().time() == inner_limit.time());
    CHECK(nested.error() == std::errc::timed_out);
    CHECK(shielded.expires().time() == pace::deadline{}.time());
    CHECK_FALSE(shielded.cancelled());
}

TEST_CASE("subscriptions can leave either end or the middle of a live source")
{
    pace::cancellation_source source;
    using registration = pace::cancellation_registration;
    std::vector<unsigned> order;
    const auto add = [&](unsigned number)
    { return std::make_unique<registration>(source.token(), [&, number] { order.push_back(number); }); };
    auto first = add(1);
    auto second = add(2);
    auto middle = add(3);
    auto fourth = add(4);
    auto tail = add(5);
    middle.reset();
    first.reset();
    tail.reset();
    auto last = add(6);
    (void)source.request_cancellation();
    auto immediate = add(7);
    require(order == std::vector<unsigned>{2, 4, 6, 7}, "callbacks were lost or reordered");
}

TEST_CASE("destroying an uncancelled source releases each surviving subscription independently")
{
    using registration = pace::cancellation_registration;
    std::vector<std::unique_ptr<registration>> listeners;
    auto marker = std::make_shared<int>(0);
    const std::weak_ptr<int> saved = marker;
    {
        pace::cancellation_source source;
        listeners.push_back(std::make_unique<registration>(source.token(), [] {}));
        listeners.push_back(std::make_unique<registration>(source.token(), [marker] { ++*marker; }));
        for (int i = 0; i < 8192; ++i)
        {
            listeners.push_back(std::make_unique<registration>(source.token(), [] {}));
        }
    }
    require(*marker == 0, "source destruction notified a listener");
    marker.reset();
    require(!saved.expired(), "registration should own its callback");
    listeners[1].reset();
    require(saved.expired(), "a surviving neighbor retained the removed callback");
}

TEST_CASE("a cancellation subscription can withdraw another pending callback")
{
    pace::cancellation_source source;
    std::unique_ptr<pace::cancellation_registration> second;
    bool removed = false;
    bool invoked = false;
    pace::cancellation_registration first(
        source.token(),
        [&]
        {
            second.reset();
            removed = true;
        }
    );
    second = std::make_unique<pace::cancellation_registration>(source.token(), [&] { invoked = true; });
    source.request_cancellation();
    CHECK(removed);
    CHECK_FALSE(invoked);
}

TEST_CASE("removing a running cancellation subscription waits for the notifying thread")
{
    pace::cancellation_source source;
    std::atomic<bool> entered{};
    std::atomic<bool> removing{};
    std::atomic<bool> finished{};
    auto listener = std::make_unique<pace::cancellation_registration>(
        source.token(),
        [&]
        {
            entered.store(true);
            entered.notify_one();
            removing.wait(false);
            std::this_thread::sleep_for(2ms);
            finished.store(true);
        }
    );
    std::thread notifying([&] { source.request_cancellation(); });
    entered.wait(false);
    removing.store(true);
    removing.notify_one();
    listener.reset();
    const bool synchronized = finished.load();
    notifying.join();
    CHECK(synchronized);
}

TEST_CASE("task groups, deadlines and local cancellation join and drain their children")
{
    pace::run(tests);
}

TEST_CASE("a group's own cancel() ends the scope early without an error")
{
    pace::run(local_cancel_tests);
}

TEST_CASE("context stop drains structured children before leaving the boundary")
{
    shutdown_tests();
}

namespace
{
// Not a coroutine: it throws before any task exists. Boundaries call it beside a cancellation token, the
// path that crashed the 32-bit MSVC build (see entry_access::invoke_bound).
pace::task<int> throw_before_starting()
{
    throw std::runtime_error("factory threw");
}

pace::task<void> synchronous_factory_tests()
{
    for (int round = 0; round < 3; ++round)
    {
        bool caught = false;
        try
        {
            (void)co_await pace::with_options({.deadline = pace::deadline::after(1h)}, throw_before_starting);
        }
        catch (const std::runtime_error& error)
        {
            caught = std::string_view(error.what()) == "factory threw";
        }
        require(caught, "with_options rethrows a synchronous factory exception");
        caught = false;
        try
        {
            co_await pace::with_task_group(
                [](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(throw_before_starting);
                    co_return;
                }
            );
        }
        catch (const std::runtime_error& error)
        {
            caught = std::string_view(error.what()) == "factory threw";
        }
        require(caught, "a task group rethrows a child factory's synchronous exception");
    }
}
} // namespace

TEST_CASE("boundaries rethrow a factory that throws before returning its task")
{
    pace::run(synchronous_factory_tests);
}

TEST_CASE("cancellation callbacks survive a failing callback and reject registration after stop")
{
    cancellation_callback_tests();
}

#ifndef _WIN32
TEST_CASE("read cancellation leaves the opposite direction armed")
{
    directional_cancel_tests();
}
#endif
