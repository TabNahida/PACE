// The excerpts of tutorial chapter 9 (docs/tutorial/09-graceful-shutdown.md), compiled by
// scripts/check_snippets.py.
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <chrono>

pace::task<void> wait_an_hour(pace::io_context& io)
{
    // [doc:tutorial-shutdown-catch]
    try
    {
        co_await io.sleep_for(std::chrono::hours(1));
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
        // Release synchronous application resources and finish this task.
    }
    // [doc:end]
}

// [doc:tutorial-shutdown-drain]
pace::task<void> drain_connections(
    pace::io_context& io,
    pace::tcp::listener& listener,
    const std::size_t& active_connections,
    std::chrono::milliseconds grace
)
{
    listener.close();
    const auto deadline = std::chrono::steady_clock::now() + grace;
    while (active_connections != 0 && std::chrono::steady_clock::now() < deadline)
    {
        co_await io.sleep_for(std::chrono::milliseconds(1));
    }
    io.stop();
}

// [doc:end]

pace::task<void> accept_loop(pace::tcp::listener& listener)
{
    for (;;)
    {
        (void)co_await listener.accept();
    }
}

// [doc:tutorial-shutdown-signal]
pace::task<void> serve_until_signal(pace::tcp::listener& listener)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(accept_loop(listener)); // your accept loop from chapter 5
            co_await pace::wait_for_signal({pace::process_signal::interrupt, pace::process_signal::terminate});
            group.cancel();
        }
    );
}

// [doc:end]
