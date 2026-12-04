#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>
#include <string>
using namespace std::chrono_literals;

pace::task<std::string> main_task()
{
    co_return co_await pace::with_task_group(
        {.deadline = pace::deadline::after(2s)},
        [](pace::task_group& group) -> pace::task<std::string>
        {
            auto first = group.spawn(
                []() -> pace::task<std::string>
                {
                    co_await pace::sleep_for(10ms);
                    co_return "Hello";
                }
            );
            auto second = group.spawn(
                []() -> pace::task<std::string>
                {
                    co_await pace::sleep_for(5ms);
                    co_return "structured PACE";
                }
            );
            auto a = co_await std::move(first);
            auto b = co_await std::move(second);
            co_return a + ", " + b + "!";
        }
    );
}

int main()
{
    try
    {
        std::cout << pace::run(main_task) << '\n';
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
