// Fuzz input: one selector byte, then a field value or URL as a peer sends it. Covers the shared HTTP field and
// authority parsers that the protocol servers call on every request: Priority (RFC 9218), absolute URLs and CONNECT
// authorities, Host and :authority for virtual hosts, the HTTP/2 and HTTP/3 pseudo-header and field checks, Cookie
// joining, the Capsule-Protocol structured field of an HTTP datagram tunnel response and the quarter stream ID of
// an HTTP/3 datagram.

#include <pace/http/header_map.hpp>
#include "http/datagram.hpp"
#include "http/dispatch.hpp"
#include "http/host_pattern.hpp"
#include "http/multiplex_fields.hpp"
#include "http/priority.hpp"
#include "http/url.hpp"
#include "http3/datagram.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
// Splits "first\nsecond" in two; the second part is empty without a line break.
std::pair<std::string_view, std::string_view> split(std::string_view text)
{
    const auto end = text.find('\n');
    if (end == std::string_view::npos)
    {
        return {text, {}};
    }
    return {text.substr(0, end), text.substr(end + 1)};
}

void priority(std::string_view text)
{
    const auto parsed = pace::http::parse_priority(text);
    if (parsed.urgency > 7)
    {
        std::abort();
    }
}

void url(std::string_view text)
{
    try
    {
        const auto parsed = pace::http::http_url::parse_url(text);
        if (parsed.host.empty() || parsed.target.empty() || parsed.target.front() != '/')
        {
            std::abort();
        }
    }
    catch (const std::invalid_argument&)
    {
    }
    (void)pace::http::http_url::valid_connect_authority(text);
}

void authority(std::string_view text)
{
    try
    {
        const auto parsed = pace::http::parse_authority(text);
        if (parsed.name.empty())
        {
            std::abort();
        }
    }
    catch (const std::invalid_argument&)
    {
    }
    try
    {
        (void)pace::http::host_pattern::parse(text);
    }
    catch (const std::invalid_argument&)
    {
    }
}

void multiplex(std::string_view text)
{
    namespace fields = pace::http::multiplex_fields;
    const auto [first, second] = split(text);
    (void)fields::valid_authority(text);
    (void)fields::valid_host_field(text);
    (void)fields::valid_field_value(text);
    (void)fields::valid_scheme(text);
    (void)fields::valid_path(first, second);
    (void)fields::valid_regular_field(first, second);
}

void cookies(std::string_view text)
{
    pace::http::header_map headers;
    std::size_t total = 0;
    while (!text.empty())
    {
        const auto [line, rest] = split(text);
        headers.push_back({.name = line.size() % 3 == 0 ? "other" : "cookie", .value = std::string(line)});
        total += line.size();
        text = rest;
    }
    pace::http::join_cookie_fields(headers);
    std::size_t joined = 0;
    for (const auto& field : headers)
    {
        joined += field.value.size();
    }
    // Joining adds "; " between values and never drops one.
    if (joined < total)
    {
        std::abort();
    }
}

void capsule_protocol(std::string_view text)
{
    const auto [value, other] = split(text);
    pace::http::response incoming;
    incoming.content_type.clear();
    incoming.headers.push_back({.name = "capsule-protocol", .value = std::string(value)});
    if (!other.empty())
    {
        incoming.headers.push_back({.name = "Capsule-Protocol", .value = std::string(other)});
    }
    try
    {
        pace::http::datagram_access::validate(incoming, true);
    }
    catch (const pace::http::protocol_error&)
    {
    }
}

void http3_datagram(std::string_view text)
{
    const auto parsed = pace::http3::wire::parse_datagram(text);
    if (parsed && (parsed->stream < 0 || parsed->stream % 4 != 0 || parsed->payload.size() >= text.size()))
    {
        std::abort();
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0)
    {
        return 0;
    }
    const std::string_view text(reinterpret_cast<const char*>(data) + 1, size - 1);
    switch (data[0] % 7)
    {
        case 0:
            priority(text);
            break;
        case 1:
            url(text);
            break;
        case 2:
            authority(text);
            break;
        case 3:
            multiplex(text);
            break;
        case 4:
            cookies(text);
            break;
        case 5:
            capsule_protocol(text);
            break;
        default:
            http3_datagram(text);
            break;
    }
    return 0;
}
