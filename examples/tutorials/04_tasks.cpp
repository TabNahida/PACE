#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>
#include <string>

pace::task<std::string> greet(pace::io_context& io)
{
    co_await io.sleep_for(std::chrono::milliseconds(10));
    co_return "Hello, PACE";
}

int main()
{
    try
    {
        std::cout << pace::run(greet) << '\n';
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
