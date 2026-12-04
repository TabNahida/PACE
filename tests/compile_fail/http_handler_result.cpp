// An HTTP handler that returns text instead of a response.
// expect: HTTP handler: a callable taking http::request (or nothing) must return http::response or task<http::response>
#include <pace/http.hpp>

void use(pace::http::router& routes)
{
#ifdef PACE_FIXED
    routes.get("/", [](const pace::http::request&) { return pace::http::text("hello"); });
#else
    routes.get("/", [](const pace::http::request&) { return std::string("hello"); });
#endif
}
