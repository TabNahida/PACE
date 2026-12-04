// A split-mode ECH route that does not take the ech_route.
// expect: tls::serve_ech_frontend: the route must be callable with a const ech_route&
#include <pace/tls.hpp>

pace::task<void> use(pace::tcp::stream client, pace::tls::ech_keys keys)
{
#ifdef PACE_FIXED
    auto route = [](const pace::tls::ech_route&) { return pace::tcp::connect({"127.0.0.1", 8443}); };
#else
    auto route = [] { return pace::tcp::connect({"127.0.0.1", 8443}); };
#endif
    co_await pace::tls::serve_ech_frontend(std::move(client), std::move(keys), route);
}
