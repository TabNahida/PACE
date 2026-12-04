// A SOCKS5 authentication method without its method number.
// expect: SOCKS5 authentication method: needs a constant `static constexpr std::uint8_t id`
#include <pace/proxy.hpp>

namespace proxy = pace::proxy;

struct token_method
{
#ifdef PACE_FIXED
    static constexpr std::uint8_t id = 0x80;
#endif
    pace::task<std::string> authenticate(proxy::stream&, proxy::role, std::size_t) const
    {
        co_return "token";
    }
};

pace::task<void> use(pace::tcp::listener& listener)
{
    co_await proxy::serve(listener, {}, proxy::authentication(token_method{}));
}
