// A relay observer whose before_write() cannot suspend.
// expect: relay observer: needs a member task<void> before_write(relay_direction, std::size_t bytes)
#include <pace/net.hpp>

struct byte_budget
{
    std::size_t left = 1 << 20;
#ifdef PACE_FIXED
    pace::task<void> before_write(pace::relay_direction, std::size_t bytes)
    {
        left -= bytes;
        co_return;
    }
#else
    void before_write(pace::relay_direction, std::size_t bytes)
    {
        left -= bytes;
    }
#endif
};

pace::task<void> use(pace::tcp::stream& a, pace::tcp::stream& b)
{
    co_await pace::relay(a, b, {}, byte_budget{});
}
