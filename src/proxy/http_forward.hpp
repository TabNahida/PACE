#pragma once

#include <pace/proxy/chain.hpp>
#include "http/url.hpp"

namespace pace::proxy
{
struct http_forward
{
    static bool available(const chain& route) noexcept;
    static task<stream> connect(const chain& route);
    static void prepare(const chain& route, const http::http_url::destination& url, http::request& request);
};
} // namespace pace::proxy
