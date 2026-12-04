#pragma once

#include <string>
#include <utility>

namespace pace::http1
{
// Keep the extra copy for a single write bounded to one TLS plaintext record.
inline constexpr std::size_t max_coalesced_response_body = 16384;

inline std::string take_large_response_body(std::string& body)
{
    if (body.size() > max_coalesced_response_body)
    {
        return std::exchange(body, {});
    }
    return {};
}
} // namespace pace::http1
