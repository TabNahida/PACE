#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>

pace::task<void> waiting(pace::io_context& io, bool& cancelled)
{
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
        cancelled = true;
    }
}

int main()
{
    try
    {
        pace::io_context io;
        bool cancelled = false;
        auto stop = io.call_after(std::chrono::milliseconds(10), [&io] { io.stop(); });
        io.spawn(waiting(io, cancelled));
        io.run();
        if (!cancelled)
        {
            throw std::runtime_error("cancellation was not observed");
        }
        std::cout << "Cancelled and drained\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
