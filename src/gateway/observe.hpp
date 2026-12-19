#pragma once

#include <pace/http/app.hpp>

#include <atomic>

namespace pace::http::detail
{
struct connection_counts
{
    std::atomic<std::uint64_t> active{}, accepted{}, rejected{};
};

// Optional site decoration at startup. No wrapper or callback on unobserved sites.
struct app_access
{
    using decorator = std::function<handler(std::size_t, handler)>;
    static void decorate(app& server, decorator wrap, connection_counts* connections);
};
} // namespace pace::http::detail
