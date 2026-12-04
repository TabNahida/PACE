#include <pace/http/router.hpp>
#include <pace/http2.hpp>
#include "fuzz/loopback.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http2::limits bounds;
    bounds.max_body_bytes = 65536;
    bounds.max_requests_per_connection = 32;
    pace::http::router routes;
    routes.mount("/", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
    pace::fuzz::feed_server(
        pace::fuzz::as_string_view(data, size),
        [&](pace::tcp::stream stream)
        { return pace::http2::serve_connection(std::move(stream), routes, {.bounds = bounds}); }
    );
    return 0;
}
