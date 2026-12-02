#pragma once
#include <pace/dns/records.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::dns::wire
{
struct question
{
    std::uint16_t id;
    std::string name;
    record_type type;
    std::string packet;
    std::string original_labels; // Unrandomized wire labels for names compressed against the question.
};

struct message
{
    std::uint16_t id, flags;
    unsigned rcode;
    std::string name;
    record_type type = record_type::a;
    std::vector<record> records;

    struct edns
    {
        std::uint16_t udp_size;
        std::uint8_t version;
        std::uint16_t flags;
        std::optional<std::uint16_t> keepalive; // In units of 100 ms. Only used by stream transports.
        bool has_keepalive = false;
    };

    std::optional<edns> extension;

    struct authority
    {
        std::string zone;
        std::uint32_t ttl;
    };

    std::vector<authority> negative;
};

enum class special_domain
{
    ordinary,
    localhost,
    onion
};

special_domain classify_name(std::string_view name);
std::string normalize_name(std::string_view name);
void validate_name(std::string_view name);
question encode(std::string_view name, record_type type, bool randomize_case, bool edns = true);
std::string dot_packet(const question& q);
question encrypted_question(const question& q);
bool matches(const message& msg, const question& q, bool strict);
message decode(std::string_view packet);
std::optional<message> decode_reply(std::string_view packet, const question& expected, bool strict, bool truncated);
void append16(std::string& data, std::uint16_t value);
[[noreturn]] void malformed();
} // namespace pace::dns::wire
