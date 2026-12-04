// The excerpts of tutorial chapter 4 (docs/tutorial/04-tasks-and-timers.md), compiled by scripts/check_snippets.py.
#include <pace/runtime.hpp>

#include <chrono>
#include <string>

pace::task<std::string> greet(pace::io_context& io, std::string name)
{
    co_await io.sleep_for(std::chrono::milliseconds(10));
    co_return "Hello, " + name;
}

pace::task<void> service(pace::io_context& io)
{
    co_await io.yield();
}

void pass_owned_inputs()
{
    // [doc:tutorial-tasks-factory]
    const auto message = pace::run([](pace::io_context& io) { return greet(io, "reader"); });
    // [doc:end]
    // [doc:tutorial-tasks-capture]
    const auto answer = pace::run(
        [value = 42](pace::io_context& io) -> pace::task<int>
        {
            co_await io.yield();
            co_return value;
        }
    );
    // [doc:end]
    (void)message;
    (void)answer;
}

pace::task<std::string> parent(pace::io_context& io)
{
    // [doc:tutorial-tasks-child]
    const auto message = co_await greet(io, "reader");
    // [doc:end]
    co_return message;
}

void take_explicit_control()
{
    // [doc:tutorial-tasks-manual]
    pace::io_context io;
    io.spawn(service(io)); // service returns task<void>
    io.run();              // Returns only after someone calls io.stop().
    // [doc:end]
}
