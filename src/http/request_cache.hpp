#pragma once

namespace pace::http::detail
{
// Replaying decoded request fields is optional. Each protocol still maintains
// its own compression state and may recycle scratch storage between parses.
#ifdef PACE_NO_HTTP_REQUEST_CACHE
inline constexpr bool cache_request_fields = false;
#else
inline constexpr bool cache_request_fields = true;
#endif
} // namespace pace::http::detail
