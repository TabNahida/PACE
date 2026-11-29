#pragma once
#include <cstdint>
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
    std::string_view key_exchange;
};

/// Wire order and wire IDs. An absent SNI, ALPN or supported_versions extension
/// yields an empty field. All views are borrowed until the callback returns.
struct client_hello
{
    /// SNI host name.
    std::string_view server_name;
    /// Offered ALPN protocols.
    std::vector<std::string_view> alpn_protocols;
    /// supported_versions extension.
    std::vector<std::uint16_t> supported_versions;
    /// Offered cipher suites.
    std::vector<std::uint16_t> cipher_suites;
    /// key_share extension.
    std::vector<client_hello_key_share> key_shares;
    /// legacy_version field.
    std::uint16_t legacy_version = 0;
    /// legacy_session_id field.
    std::string_view session_id;
    /// The exact handshake message, including its four-byte handshake header.
    std::string_view raw_message;
};

/// Parse a complete ClientHello handshake frame. Returned views borrow the supplied message.
client_hello parse_client_hello(std::string_view message);
} // namespace pace::tls
