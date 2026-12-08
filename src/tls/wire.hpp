#pragma once

#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"

#ifdef PACE_HAS_CRYPTO
#include <bitset>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <system_error>

namespace pace::tls::wire
{
using crypto::detail::as_uint;
using crypto::detail::buffer;
using crypto::detail::buffer_of;
using crypto::detail::bytes;
using crypto::detail::chars;
using crypto::detail::octets;

// TLS AlertDescription values used by both record protocols.
enum class alert_description : std::uint8_t
{
    unexpected_message = 10,
    bad_record_mac = 20,
    record_overflow = 22,
    handshake_failure = 40,
    bad_certificate = 42,
    illegal_parameter = 47,
    decode_error = 50,
    decrypt_error = 51,
    protocol_version = 70,
    internal_error = 80,
    no_renegotiation = 100,
    missing_extension = 109,
    unsupported_extension = 110,
    unrecognized_name = 112,
    certificate_required = 116,
    no_application_protocol = 120,
    ech_required = 121
};

struct protocol_error : std::system_error
{
    protocol_error(const char* reason, alert_description value)
        : std::system_error(std::make_error_code(std::errc::protocol_error), reason)
        , description(value)
    {
    }

    alert_description description;
};

// Handshake buffering limits, counting the four-byte message header. A certificate chain may fill the whole
// handshake limit. ClientHello and ServerHello, which arrive before any authentication, are capped near 128 KiB as
// other stacks do (BoringSSL, OpenSSL's CLIENT_HELLO_MAX_LENGTH); inspect_client_hello applies the same cap.
inline constexpr std::size_t handshake_size_limit = std::size_t{2} * 1024 * 1024;
inline constexpr std::size_t hello_size_limit = std::size_t{128} * 1024;

constexpr std::size_t handshake_message_limit(unsigned type) noexcept
{
    return type == 1 || type == 2 ? hello_size_limit : handshake_size_limit;
}

[[noreturn]] inline void reject(const char* reason, alert_description alert = alert_description::decode_error)
{
    throw protocol_error(reason, alert);
}

class reader
{
public:
    explicit reader(bytes input)
        : bytes_(input)
    {
    }

    bytes take(std::size_t size)
    {
        if (size > bytes_.size())
        {
            reject("truncated TLS field");
        }
        auto result = bytes_.first(size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    std::uint32_t integer(unsigned width)
    {
        std::uint32_t value{};
        for (auto byte : take(width))
        {
            value = (value << 8) | as_uint(byte);
        }
        return value;
    }

    bytes vector(unsigned width)
    {
        return take(integer(width));
    }

    std::size_t remaining() const noexcept
    {
        return bytes_.size();
    }

    bool empty() const noexcept
    {
        return bytes_.empty();
    }

    void end() const
    {
        if (!empty())
        {
            reject("trailing TLS data");
        }
    }

private:
    bytes bytes_;
};

inline void integer(buffer& out, unsigned width, std::size_t value)
{
    if (width > 4 || value >= (std::uint64_t{1} << (width * 8)))
    {
        throw std::length_error("TLS field length overflow");
    }
    while (width)
    {
        --width;
        out.push_back(static_cast<std::byte>(value >> (width * 8)));
    }
}

inline void append(buffer& out, bytes value)
{
    out.insert(out.end(), value.begin(), value.end());
}

inline void vector(buffer& out, unsigned width, bytes value)
{
    integer(out, width, value.size());
    append(out, value);
}

inline void extension(buffer& out, std::uint16_t type, bytes value)
{
    integer(out, 2, type);
    vector(out, 2, value);
}

template <typename Visit>
void extensions(reader& message, Visit visit)
{
    const auto block = message.vector(2);
    message.end();
    // A duplicate makes the whole block malformed (RFC 8446 section 4.2), whatever its first copy says.
    reader scan(block);
    std::bitset<65536> seen;
    while (!scan.empty())
    {
        auto type = static_cast<std::uint16_t>(scan.integer(2));
        if (seen.test(type))
        {
            reject("duplicate TLS extension");
        }
        seen.set(type);
        scan.vector(2);
    }
    reader list(block);
    while (!list.empty())
    {
        auto type = static_cast<std::uint16_t>(list.integer(2));
        auto value = list.vector(2);
        visit(type, value);
    }
}

inline bytes text(std::string_view value)
{
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

inline buffer copy(bytes input)
{
    return {input.begin(), input.end()};
}
} // namespace pace::tls::wire
#endif
