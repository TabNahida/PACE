#pragma once

namespace pace::http::detail
{
// Independent messages decode their own fields and generate their own
// response framing. Protocol compression tables, constant fields, Date,
// shared file metadata and reusable scratch storage remain available.
#ifdef PACE_NO_HTTP_REQUEST_CACHE
inline constexpr bool cache_request_fields = false;
#else
inline constexpr bool cache_request_fields = true;
#endif
} // namespace pace::http::detail
