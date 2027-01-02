#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace pace::http2::wire
{
inline constexpr std::size_t frame_header_size = 9;
inline constexpr std::uint32_t stream_id_mask = 0x7fff'ffff;
inline constexpr std::string_view client_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

struct frame_header
{
    std::uint32_t length = 0;
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::int32_t stream_id = 0;
};

inline std::uint32_t read_uint(std::string_view bytes)
{
    std::uint32_t result = 0;
    for (unsigned char byte : bytes)
    {
        result = (result << 8) | byte;
    }
    return result;
}

inline void append_uint(std::string& bytes, std::uint32_t value, unsigned octets)
{
    for (unsigned remaining = octets; remaining > 0; --remaining)
    {
        bytes.push_back(static_cast<char>(value >> ((remaining - 1) * 8)));
    }
}

inline std::optional<frame_header> read_frame_header(std::string_view bytes)
{
    if (bytes.size() < frame_header_size)
    {
        return {};
    }
    return frame_header{
        read_uint(bytes.substr(0, 3)),
        static_cast<std::uint8_t>(bytes[3]),
        static_cast<std::uint8_t>(bytes[4]),
        static_cast<std::int32_t>(read_uint(bytes.substr(5, 4)) & stream_id_mask)
    };
}

template <std::size_t extra = 0>
inline std::array<char, frame_header_size + extra> make_frame_header(
    std::uint8_t type,
    std::uint8_t flags,
    std::int32_t id,
    std::size_t length
)
{
    const auto stream = static_cast<std::uint32_t>(id);
    return {
        static_cast<char>(length >> 16),
        static_cast<char>(length >> 8),
        static_cast<char>(length),
        static_cast<char>(type),
        static_cast<char>(flags),
        static_cast<char>(stream >> 24),
        static_cast<char>(stream >> 16),
        static_cast<char>(stream >> 8),
        static_cast<char>(stream)
    };
}

inline void write_frame_header(
    std::string& bytes,
    std::uint8_t type,
    std::uint8_t flags,
    std::int32_t id,
    std::size_t length
)
{
    const auto header = make_frame_header(type, flags, id, length);
    bytes.append(header.data(), header.size());
}

inline void write_frame(
    std::string& bytes,
    std::uint8_t type,
    std::uint8_t flags,
    std::int32_t id,
    std::string_view payload
)
{
    // WINDOW_UPDATE, RST_STREAM and short indexed header blocks
    // often carry exactly one word. Append the whole frame once.
    constexpr auto small = sizeof(std::uint32_t);
    if (payload.size() == small)
    {
        auto frame = make_frame_header<small>(type, flags, id, small);
        std::memcpy(frame.data() + frame_header_size, payload.data(), small);
        bytes.append(frame.data(), frame.size());
        return;
    }
    write_frame_header(bytes, type, flags, id, payload.size());
    bytes.append(payload);
}
} // namespace pace::http2::wire
