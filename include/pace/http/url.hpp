#pragma once

#include <pace/http/header_map.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::http
{
/// Decode %HH octets. A literal '+' stays '+'. Malformed escapes return nullopt.
[[nodiscard]] std::optional<std::string> percent_decode(std::string_view text);
/// Encode every byte outside the URI unreserved set, including '/' and '+'.
[[nodiscard]] std::string percent_encode(std::string_view text);

/// Owned, decoded query or form fields, in wire order and including repeated names.
class query_params
{
public:
    using value_type = std::pair<std::string, std::string>;

    [[nodiscard]] std::size_t size() const noexcept
    {
        return fields_.size();
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return fields_.empty();
    }

    [[nodiscard]] auto begin() const noexcept
    {
        return fields_.begin();
    }

    [[nodiscard]] auto end() const noexcept
    {
        return fields_.end();
    }

    [[nodiscard]] const value_type& operator[](std::size_t index) const noexcept
    {
        return fields_[index];
    }

    /// Borrow the first value with this case-sensitive name, including an empty value.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const noexcept;

private:
    std::vector<value_type> fields_;
    friend std::optional<query_params> parse_query(std::string_view, std::size_t);
};

/// Read a query without '?' or an application/x-www-form-urlencoded body. Skip empty fields
/// between '&' separators. A malformed escape or more than max_fields entries returns nullopt.
[[nodiscard]] std::optional<query_params> parse_query(std::string_view text, std::size_t max_fields = 1000);

/// Borrow the first matching value across all Cookie fields. Names are case sensitive.
/// Surrounding quotes are omitted. The value is never percent-decoded.
[[nodiscard]] std::optional<std::string_view> cookie(const header_map& headers, std::string_view name) noexcept;

enum class cookie_same_site
{
    strict,
    lax,
    none
};

/// One Set-Cookie field. Empty path and domain omit the respective attributes.
struct set_cookie
{
    std::string name{};
    std::string value{};
    std::string path{};
    std::string domain{};
    std::optional<std::chrono::seconds> max_age{};
    bool secure = false;
    bool http_only = false;
    std::optional<cookie_same_site> same_site{};
};

/// Format a single field value. Throws std::invalid_argument on invalid attributes or SameSite=None without Secure.
[[nodiscard]] std::string to_string(const set_cookie& value);

/// An absolute HTTP(S) or WebSocket URL. All fields own their text.
struct url
{
    /// Lowercase http, https, ws or wss.
    std::string scheme{};
    /// Host without IPv6 brackets or port.
    std::string host{};
    /// The explicit port or the scheme default.
    std::uint16_t port = 0;
    /// Raw path and optional query, with '/' supplied for an empty path.
    std::string target{};
    /// The original authority including any brackets and explicit port.
    std::string authority{};

    /// Parse without resolving the host. HTTP fragments are omitted. WebSocket fragments are invalid.
    [[nodiscard]] static std::optional<url> parse(std::string_view text);
};
} // namespace pace::http
