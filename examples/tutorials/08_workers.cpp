#include <pace/runtime.hpp>

#include <atomic>
#include <chrono>
#include <iostream>

pace::task<void> work(pace::runtime& pool, std::size_t index, std::atomic<unsigned>& remaining)
{
    auto& io = pool.context(index);
    co_await io.sleep_for(std::chrono::milliseconds(5));
    if (remaining.fetch_sub(1) == 1)
    {
        pool.stop();
    }
}

int main()
{
    try
    {
        pace::runtime pool(2);
        std::atomic<unsigned> remaining{2};
        pool.context(0).spawn(work(pool, 0, remaining));
        pool.context(1).spawn(work(pool, 1, remaining));
        pool.run_on_current_thread();
        std::cout << "Both workers finished\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
