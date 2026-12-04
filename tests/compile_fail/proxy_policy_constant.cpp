// A whole SOCKS5 authentication policy that does not say whether it authenticates.
// expect: SOCKS5 authentication policy: needs a constant `static constexpr bool requires_authentication`
#include <pace/proxy.hpp>

namespace proxy = pace::proxy;

struct allow_listed
{
#ifdef PACE_FIXED
    static constexpr bool requires_authentication = false;
#endif
    pace::task<std::string> negotiate(
        proxy::stream& conn,
        proxy::role as,
        proxy::handshake_options options,
        proxy::command cmd
    ) const
    {
        co_return co_await proxy::authentication(proxy::no_auth{}).negotiate(conn, as, options, cmd);
    }
};

pace::task<void> use(pace::tcp::listener& listener)
{
    co_await proxy::serve(listener, {}, allow_listed{});
}
