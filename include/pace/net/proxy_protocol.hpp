#pragma once

#include <pace/net/tcp.hpp>

namespace pace::proxy_protocol
{
enum class version
{
    v1,
    v2
};

struct tlv
{
    std::uint8_t type = 0;
    std::string value;
};

struct header
{
    version format = version::v2;
    bool local = false;
    std::optional<tcp::endpoint> source{};
    std::optional<tcp::endpoint> destination{};
    std::vector<tlv> tlvs{};
    /// LOCAL bytes are opaque and never supply addresses.
    std::string local_payload{};
    std::uint8_t local_family = 0;
};

struct parsed_header
{
    header value;
    std::size_t consumed = 0;
};

/// Empty means more bytes are needed. Invalid input or a header over the limit throws std::invalid_argument.
std::optional<parsed_header> parse(std::string_view bytes, std::size_t maximum = 4096);

/// Encodes one TCP PROXY header. A header without addresses encodes UNKNOWN or UNSPEC.
std::string encode(const header& value);

/// Select addresses from trusted metadata or the downstream socket. V2 preserves V2 TLVs and opaque LOCAL data.
header forward(version format, tcp::endpoint source, tcp::endpoint destination, const header* previous = nullptr);
} // namespace pace::proxy_protocol
