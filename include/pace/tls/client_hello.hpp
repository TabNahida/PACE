#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pace::tls
{
/// One key_share entry of a ClientHello.
struct client_hello_key_share
{
    /// Named group wire ID.
    std::uint16_t group = 0;
    /// The key exchange bytes, borrowed until the callback returns.
    std::span<const std::byte> key_exchange{};
};

/// Wire order and wire IDs. An absent SNI, ALPN or supported_versions extension
/// yields an empty field. All views are borrowed until the callback returns.
struct client_hello
{
    /// SNI host name.
    std::string_view server_name{};
    /// Offered ALPN protocols.
    std::vector<std::string_view> alpn_protocols{};
    /// supported_versions extension.
    std::vector<std::uint16_t> supported_versions{};
    /// Offered cipher suites.
    std::vector<std::uint16_t> cipher_suites{};
    /// key_share extension.
    std::vector<client_hello_key_share> key_shares{};
    /// legacy_version field.
    std::uint16_t legacy_version = 0;
    /// legacy_session_id field.
    std::span<const std::byte> session_id{};
    /// The exact handshake message, including its four-byte handshake header.
    std::span<const std::byte> raw_message{};
};

/// Parse a complete ClientHello handshake message, including its four-byte header. Returned views borrow the
/// supplied message. A malformed ClientHello throws std::system_error(protocol_error): the bytes come from a peer.
[[nodiscard]] client_hello parse_client_hello(std::span<const std::byte> message);
} // namespace pace::tls
