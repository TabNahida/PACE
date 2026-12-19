#pragma once

#include <pace/http/app.hpp>
#include "http/drain.hpp"

namespace pace::http::detail
{
// Optional site decoration at startup. No wrapper or callback on unobserved sites.
struct app_access
{
    using decorator = std::function<handler(std::size_t, handler)>;
    static void decorate(app& server, decorator wrap, connection_counts* connections);
};
} // namespace pace::http::detail
