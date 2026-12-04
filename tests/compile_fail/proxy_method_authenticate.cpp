// A SOCKS5 authentication method whose authenticate() is not const.
// expect: SOCKS5 authentication method: needs a const authenticate(stream&, role, std::size_t maximum)
#include <pace/proxy.hpp>

namespace proxy = pace::proxy;

struct token_method
{
    static constexpr std::uint8_t id = 0x80;
#ifdef PACE_FIXED
    pace::task<std::string> authenticate(proxy::stream&, proxy::role, std::size_t) const
    {
        co_return "token";
    }
#else
    pace::task<std::string> authenticate(proxy::stream&, proxy::role, std::size_t)
    {
        co_return "token";
    }
#endif
};

pace::task<void> use(pace::tcp::listener& listener)
{
    co_await proxy::serve(listener, {}, proxy::authentication(token_method{}));
}
