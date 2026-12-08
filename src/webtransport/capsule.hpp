#pragma once

#include "http/capsule.hpp"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

// The capsules a WebTransport session exchanges on its CONNECT stream (draft-ietf-webtrans-http3-17 sections 5 and 6),
// the stream headers, and the mapping of application error codes.
namespace pace::webtransport::wire
{
inline constexpr std::uint64_t close_session = 0x2843;
inline constexpr std::uint64_t drain_session = 0x78ae;
inline constexpr std::uint64_t max_data = 0x190b4d3d;
inline constexpr std::uint64_t max_stream_data = 0x190b4d3e;
inline constexpr std::uint64_t max_streams_bidi = 0x190b4d3f;
inline constexpr std::uint64_t max_streams_uni = 0x190b4d40;
inline constexpr std::uint64_t data_blocked = 0x190b4d41;
inline constexpr std::uint64_t stream_data_blocked = 0x190b4d42;
inline constexpr std::uint64_t streams_blocked_bidi = 0x190b4d43;
inline constexpr std::uint64_t streams_blocked_uni = 0x190b4d44;

inline constexpr std::size_t max_close_message = 1024;
inline constexpr std::uint64_t max_stream_count = std::uint64_t{1} << 60;

// The WT_APPLICATION_ERROR range of HTTP/3 error codes (section 9.5).
inline constexpr std::uint64_t first_application_error = 0x52e4a40fa8db;
inline constexpr std::uint64_t last_application_error = 0x52e5ac983162;

// The capsule types a session reads; DATAGRAM is handled by the tunnel.
inline bool session_capsule(std::uint64_t type) noexcept
{
    return type == http::datagram_capsule || type == close_session || type == drain_session
           || (type >= max_data && type <= streams_blocked_uni);
}

// The HTTP/3 code for application code `code`, skipping the reserved code points 0x1f * N + 0x21 (section 4.4).
inline constexpr std::uint64_t to_http3_error(std::uint32_t code) noexcept
{
    return first_application_error + code + code / 0x1e;
}

// The application code of an HTTP/3 code, or empty outside the range or on a reserved code point.
inline constexpr std::optional<std::uint32_t> from_http3_error(std::uint64_t code) noexcept
{
    if (code < first_application_error || code > last_application_error || (code - 0x21) % 0x1f == 0)
    {
        return std::nullopt;
    }
    const auto shifted = code - first_application_error;
    return static_cast<std::uint32_t>(shifted - shifted / 0x1f);
}

inline bool valid_utf8(std::string_view text) noexcept
{
    std::size_t index = 0;
    while (index < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 0;
        std::uint32_t value = 0;
        if (lead < 0x80)
        {
            ++index;
            continue;
        }
        if ((lead & 0xe0) == 0xc0)
        {
            length = 2;
            value = lead & 0x1fU;
        }
        else if ((lead & 0xf0) == 0xe0)
        {
            length = 3;
            value = lead & 0x0fU;
        }
        else if ((lead & 0xf8) == 0xf0)
        {
            length = 4;
            value = lead & 0x07U;
        }
        else
        {
            return false;
        }
        if (text.size() - index < length)
        {
            return false;
        }
        for (std::size_t i = 1; i < length; ++i)
        {
            const auto next = static_cast<unsigned char>(text[index + i]);
            if ((next & 0xc0) != 0x80)
            {
                return false;
            }
            value = (value << 6) | (next & 0x3fU);
        }
        constexpr std::uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
        if (value < minimum[length] || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        {
            return false;
        }
        index += length;
    }
    return true;
}

// `message` cut to at most `limit` bytes without splitting a character; assumes valid UTF-8.
inline std::string_view truncate_utf8(std::string_view message, std::size_t limit) noexcept
{
    if (message.size() <= limit)
    {
        return message;
    }
    auto end = limit;
    while (end > 0 && (static_cast<unsigned char>(message[end]) & 0xc0) == 0x80)
    {
        --end;
    }
    return message.substr(0, end);
}

struct close_value
{
    std::uint32_t code = 0;
    std::string message;
};

// The value of WT_CLOSE_SESSION: a 32-bit code and a UTF-8 message. Throws std::invalid_argument for a message that
// is not UTF-8; a longer message is cut.
inline std::string encode_close(std::uint32_t code, std::string_view message)
{
    if (!valid_utf8(message))
    {
        throw std::invalid_argument("WebTransport close message must be UTF-8");
    }
    message = truncate_utf8(message, max_close_message);
    std::string value;
    value.reserve(4 + message.size());
    for (int shift = 24; shift >= 0; shift -= 8)
    {
        value.push_back(static_cast<char>((code >> shift) & 0xff));
    }
    value.append(message);
    return value;
}

// Empty for a malformed value: shorter than the code, a message over 1024 bytes, or not UTF-8 (section 6).
inline std::optional<close_value> parse_close(std::string_view value)
{
    if (value.size() < 4 || value.size() - 4 > max_close_message || !valid_utf8(value.substr(4)))
    {
        return std::nullopt;
    }
    std::uint32_t code = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        code = (code << 8) | static_cast<unsigned char>(value[i]);
    }
    return close_value{code, std::string(value.substr(4))};
}

// The single variable-length integer of a flow-control capsule (WT_MAX_DATA, WT_MAX_STREAMS, the BLOCKED capsules).
// Empty when malformed: truncated, trailing bytes, or a stream count above 2^60.
inline std::optional<std::uint64_t> parse_limit(std::uint64_t type, std::string_view value)
{
    const auto limit = http::take_varint(value);
    if (!limit || !value.empty())
    {
        return std::nullopt;
    }
    const bool streams = type == max_streams_bidi || type == max_streams_uni || type == streams_blocked_bidi
                         || type == streams_blocked_uni;
    if (streams && *limit > max_stream_count)
    {
        return std::nullopt;
    }
    return limit;
}

inline std::string encode_limit(std::uint64_t value)
{
    std::string bytes;
    http::append_varint(bytes, value);
    return bytes;
}

// The header of a stream this side opens: the signal value or stream type, then the session ID (section 4).
inline std::string stream_header(bool bidirectional, std::uint64_t session)
{
    std::string header;
    http::append_varint(header, bidirectional ? 0x41 : 0x54);
    http::append_varint(header, session);
    return header;
}
} // namespace pace::webtransport::wire
