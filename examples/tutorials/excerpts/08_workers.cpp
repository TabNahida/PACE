// The excerpts of tutorial chapter 8 (docs/tutorial/08-workers-and-threads.md), compiled by
// scripts/check_snippets.py.
#include <pace/runtime.hpp>

#include <exception>
#include <thread>

void choose_the_layout()
{
    // [doc:tutorial-workers-layout]
    pace::runtime runtime(2);
    // Spawn work on runtime.context(0) and runtime.context(1).
    runtime.run_on_current_thread();
    // [doc:end]
}

pace::task<void> lesson(pace::io_context& io)
{
    co_await io.yield();
}

// [doc:tutorial-workers-controlled-lesson]
pace::task<void> controlled_lesson(pace::io_context& io)
{
    co_await lesson(io);
    io.stop();
}

// [doc:end]

int run_on_an_application_thread()
{
    // [doc:tutorial-workers-thread]
    pace::io_context io;
    std::exception_ptr failure;
    io.spawn(controlled_lesson(io));
    std::thread run_thread(
        [&io, &failure]
        {
            try
            {
                io.run();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }
    );
    run_thread.join(); // controlled_lesson() stops the context; join also makes failure safe to read.
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    return 0;
    // [doc:end]
}

void submit(pace::io_context& io)
{
    // [doc:tutorial-workers-post]
    io.post([&io] { io.stop(); });
    // [doc:end]
}
