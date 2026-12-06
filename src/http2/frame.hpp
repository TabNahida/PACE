#pragma once

#include <cstdint>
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

inline void write_frame_header(
    std::string& bytes,
    std::uint8_t type,
    std::uint8_t flags,
    std::int32_t id,
    std::size_t length
)
{
    const auto stream = static_cast<std::uint32_t>(id);
    const char header[] = {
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
    bytes.append(header, sizeof(header));
}

inline void write_frame(
    std::string& bytes,
    std::uint8_t type,
    std::uint8_t flags,
    std::int32_t id,
    std::string_view payload
)
{
    write_frame_header(bytes, type, flags, id, payload.size());
    bytes.append(payload);
}
} // namespace pace::http2::wire
