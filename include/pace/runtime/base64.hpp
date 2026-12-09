#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Base64 (RFC 4648) for protocol fields: HTTP Basic credentials, WebSocket keys, DoH queries, keys in configuration.
namespace pace::base64
{
/// The 64 characters a text uses.
enum class alphabet
{
    /// RFC 4648 section 4: A-Z, a-z, 0-9, '+' and '/'.
    standard,
    /// RFC 4648 section 5, safe in URLs and file names: '-' and '_' instead of '+' and '/'.
    url
};

/// `bytes` in base64 with `letters`, padded with '=' to a multiple of four characters when `pad` is true.
[[nodiscard]] std::string encode(
    std::span<const std::byte> bytes,
    alphabet letters = alphabet::standard,
    bool pad = true
);

/// The bytes of `text` (any octets, not only characters) in base64.
[[nodiscard]] std::string encode(std::string_view text, alphabet letters = alphabet::standard, bool pad = true);

/// The bytes `text` encodes with `letters`, or empty when it is not base64: a character outside the alphabet
/// (whitespace included), a length that no encoding has, padding that does not complete the last group, or unused
/// bits that are not zero. Padding may be omitted.
[[nodiscard]] std::optional<std::vector<std::byte>> decode(
    std::string_view text,
    alphabet letters = alphabet::standard
);
} // namespace pace::base64
