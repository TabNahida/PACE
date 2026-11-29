#pragma once
#include <pace/dns/records.hpp>

#include <optional>
#include <string_view>

namespace pace::dns::wire
{
struct question
{
    std::uint16_t id;
    std::string name;
    record_type type;
    std::string packet;
};

struct message
{
    std::uint16_t id, flags;
    unsigned rcode;
    std::string name;
    record_type type;
    std::vector<record> records;

    struct authority
    {
        std::string zone;
        std::uint32_t ttl;
    };

    std::vector<authority> negative;
};

void validate_name(std::string_view name);
question encode(std::string name, record_type type, bool randomize_case);
bool matches(const message& msg, const question& q, bool strict);
message decode(std::string_view packet);
void append16(std::string& data, std::uint16_t value);
[[noreturn]] void malformed();
} // namespace pace::dns::wire
