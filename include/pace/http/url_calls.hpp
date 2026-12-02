#pragma once

#include <pace/http/types.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/runtime/this_context.hpp>

namespace pace::http::url_calls
{
// Bounds selects the protocol overload of async_fetch by argument-dependent lookup.
inline request get_request()
{
    return {.method = "GET", .target = {}, .version = {}, .body = {}};
}

inline request post_request(std::string body, std::string type)
{
    return {
        .method = "POST",
        .target = {},
        .version = {},
        .headers = {{"Content-Type", std::move(type)}},
        .body = std::move(body)
    };
}

template <class Bounds, class... Options>
task<response> current(std::string url, request message, Bounds bounds, Options... options)
{
    co_return co_await async_fetch(this_context(), std::move(url), std::move(message), bounds, options...);
}

template <class Bounds, class... Options>
response blocking(std::string url, request message, blocking_options wait, Bounds bounds, Options... options)
{
    return blocking_call(
        [&](io_context& io) { return async_fetch(io, std::move(url), std::move(message), bounds, options...); },
        std::move(wait)
    );
}

template <class Trust, class Bounds, class... Options>
response trusted(
    const Trust& trust,
    std::string url,
    request message,
    blocking_options wait,
    Bounds bounds,
    Options... options
)
{
    return blocking_call(
        [&](io_context& io) { return async_fetch(io, trust, std::move(url), std::move(message), bounds, options...); },
        std::move(wait)
    );
}
} // namespace pace::http::url_calls
