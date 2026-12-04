#pragma once

#include <pace/http/types.hpp>

#include <string>
#include <utility>

// Implementation support for the inline URL calls of HTTP/1, HTTP/2 and HTTP/3. Not part of the API.
namespace pace::http::detail
{
/// A GET request whose target and Host the URL call fills in.
inline request get_request()
{
    return {.method = "GET", .target = {}, .version = {}, .body = {}};
}

/// A POST request of `body` with a Content-Type of `type`; the URL call fills in the target and Host.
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
} // namespace pace::http::detail
