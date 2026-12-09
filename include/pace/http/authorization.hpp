#pragma once

#include <optional>
#include <string>
#include <string_view>

// HTTP Basic authentication (RFC 7617) for Authorization and Proxy-Authorization fields.
namespace pace::http
{
/// A user name and password from Basic credentials.
struct basic_credentials
{
    std::string username{};
    std::string password{};
};

/// The credentials of an Authorization or Proxy-Authorization value that uses the Basic scheme: the scheme name in
/// any case, one or more spaces, and the base64 (RFC 4648 section 4) of "username:password", split at the first
/// colon. Empty for another scheme or a malformed value: no colon, invalid base64, more than one token, or a control
/// character in the user name or password. Spaces and tabs around the value are ignored. Never throws for bad input.
[[nodiscard]] std::optional<basic_credentials> parse_basic_authorization(std::string_view value);

/// The value of an Authorization or Proxy-Authorization field carrying Basic credentials: "Basic " and the base64
/// of "username:password". The bytes are sent as given (RFC 7617 recommends UTF-8). A user name containing a colon,
/// or a control character in either part, throws std::invalid_argument, because the receiver could not recover them.
[[nodiscard]] std::string basic_authorization(std::string_view username, std::string_view password);
} // namespace pace::http
