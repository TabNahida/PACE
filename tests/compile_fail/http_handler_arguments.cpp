// An HTTP handler that takes something other than the request.
// expect: HTTP handler: expected a callable taking http::request (or nothing)
#include <pace/http.hpp>

void use(pace::http::router& routes)
{
#ifdef PACE_FIXED
    routes.get("/", [](pace::http::request incoming) { return pace::http::text(incoming.target); });
#else
    routes.get("/", [](std::string_view target) { return pace::http::text(std::string(target)); });
#endif
}
