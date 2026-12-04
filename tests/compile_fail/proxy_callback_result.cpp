// A SOCKS5 authorization callback that answers bool where the server needs an access_decision.
// expect: proxy::policy_callback<R(Args...)>: the callable must be invocable as const with Args...
#include <pace/proxy.hpp>

namespace proxy = pace::proxy;

void use(proxy::server_options& options)
{
#ifdef PACE_FIXED
    options.authorize = [](const proxy::access_request&) { return proxy::access_decision{.allow = true}; };
#else
    options.authorize = [](const proxy::access_request&) { return true; };
#endif
}
