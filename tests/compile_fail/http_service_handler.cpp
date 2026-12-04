// An HTTP service whose as_handler() returns a response.
// expect: HTTP handler service: as_handler() must be a const member function returning http::handler
#include <pace/http.hpp>

struct health
{
#ifdef PACE_FIXED
    pace::http::handler as_handler() const
    {
        return pace::http::make_handler([] { return pace::http::text("ok"); });
    }
#else
    pace::http::response as_handler() const
    {
        return pace::http::text("ok");
    }
#endif
};

void use(pace::http::router& routes)
{
    routes.mount("/health", health{});
}
