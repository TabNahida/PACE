// A SOCKS5 hop policy whose negotiate() takes the wrong arguments.
// expect: SOCKS5 authentication policy: needs a const negotiate(stream&, role, handshake_options, command)
#include <pace/proxy.hpp>

namespace proxy = pace::proxy;

struct anonymous
{
    static constexpr bool requires_authentication = false;
#ifdef PACE_FIXED
    pace::task<std::string> negotiate(
        proxy::stream& conn,
        proxy::role as,
        proxy::handshake_options options,
        proxy::command cmd
    ) const
    {
        co_return co_await proxy::authentication(proxy::no_auth{}).negotiate(conn, as, options, cmd);
    }
#else
    pace::task<std::string> negotiate(proxy::stream& conn, proxy::role as) const
    {
        co_return co_await proxy::authentication(proxy::no_auth{}).negotiate(conn, as);
    }
#endif
};

void use(proxy::chain& route)
{
    route.append("socks5://127.0.0.1:1080", anonymous{});
}
