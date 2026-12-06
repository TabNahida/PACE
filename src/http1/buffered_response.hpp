#pragma once

#include <string>
#include <utility>

namespace pace::http1
{
// Keep the extra copy for a single write bounded to one TLS plaintext record.
inline constexpr std::size_t max_coalesced_response_body = 16384;

// A write owns its wire bytes until the transport completes. Keep at most one small, empty
// allocation per thread for the next write, including when several connections are suspended.
struct response_buffer
{
    std::string bytes;

    response_buffer()
    {
        bytes.swap(spare());
    }

    response_buffer(const response_buffer&) = delete;
    response_buffer& operator=(const response_buffer&) = delete;

    ~response_buffer()
    {
        auto& available = spare();
        if (bytes.capacity() <= max_coalesced_response_body && bytes.capacity() > available.capacity())
        {
            bytes.clear();
            bytes.swap(available);
        }
    }

private:
    static std::string& spare()
    {
        thread_local std::string buffer;
        return buffer;
    }
};

inline std::string take_large_response_body(std::string& body)
{
    if (body.size() > max_coalesced_response_body)
    {
        return std::exchange(body, {});
    }
    return {};
}
} // namespace pace::http1
