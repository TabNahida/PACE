#include "dns/wire.hpp"

#include <pace/dns/resolver.hpp>
#include <pace/net/buffer.hpp>
#include <pace/runtime/ascii.hpp>
#include "net/socket_address.hpp"
#include "runtime/random_bytes.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::dns
{
namespace
{
enum svc_key : std::uint16_t
{
    mandatory = 0,
    alpn = 1,
    no_default_alpn = 2,
    port = 3,
    ipv4hint = 4,
    ech = 5,
    ipv6hint = 6,
    invalid = 65535
};

const service_parameter* find_parameter(const service_binding& binding, std::uint16_t key)
{
    auto found = std::find_if(
        binding.parameters.begin(),
        binding.parameters.end(),
        [key](const auto& param) { return param.key == key; }
    );
    return found == binding.parameters.end() ? nullptr : &*found;
}

std::uint16_t parameter_word(std::string_view bytes)
{
    if (bytes.size() < 2)
    {
        wire::malformed();
    }
    return static_cast<std::uint16_t>(
        (static_cast<unsigned char>(bytes[0]) << 8) | static_cast<unsigned char>(bytes[1])
    );
}

template <class Consume>
void read_alpn(std::string_view bytes, Consume consume)
{
    if (bytes.empty())
    {
        wire::malformed();
    }
    while (!bytes.empty())
    {
        auto size = static_cast<unsigned char>(bytes.front());
        bytes.remove_prefix(1);
        if (size == 0 || size > bytes.size())
        {
            wire::malformed();
        }
        consume(bytes.substr(0, size));
        bytes.remove_prefix(size);
    }
}

void check_hint_size(std::string_view bytes, std::size_t width)
{
    if (bytes.empty() || bytes.size() % width != 0)
    {
        wire::malformed();
    }
}

std::string address_text(std::string_view bytes, bool ipv4)
{
    // Copy into aligned storage for implementations that read the native address structure.
    in6_addr native{};
    std::memcpy(&native, bytes.data(), bytes.size());
    char text[INET6_ADDRSTRLEN]{};
    if (!inet_ntop(ipv4 ? AF_INET : AF_INET6, &native, text, sizeof(text)))
    {
        wire::malformed();
    }
    return text;
}

std::vector<std::string> address_hints(const service_binding& binding, bool ipv4)
{
    std::vector<std::string> result;
    if (const auto* param = find_parameter(binding, ipv4 ? svc_key::ipv4hint : svc_key::ipv6hint))
    {
        std::string_view bytes = as_string_view(param->value);
        const std::size_t width = ipv4 ? 4 : 16;
        check_hint_size(bytes, width);
        for (; !bytes.empty(); bytes.remove_prefix(width))
        {
            result.push_back(address_text(bytes.substr(0, width), ipv4));
        }
    }
    return result;
}

void check_ech(std::string_view bytes)
{
    const auto size = parameter_word(bytes);
    bytes.remove_prefix(2);
    if (size < 4 || size != bytes.size())
    {
        wire::malformed();
    }
    for (; !bytes.empty();)
    {
        // TLS owns the contents of each ECHConfig. DNS validates its framing, including unknown versions.
        if (bytes.size() < 4)
        {
            wire::malformed();
        }
        const auto length = parameter_word(bytes.substr(2));
        bytes.remove_prefix(4);
        if (length > bytes.size())
        {
            wire::malformed();
        }
        bytes.remove_prefix(length);
    }
}

void validate_parameters(const service_binding& binding)
{
    for (const auto& parameter : binding.parameters)
    {
        const auto key = parameter.key;
        const auto bytes = as_string_view(parameter.value);
        switch (key)
        {
            case svc_key::mandatory:
            {
                check_hint_size(bytes, 2);
                std::uint16_t previous = 0;
                auto available = binding.parameters.begin();
                for (std::string_view keys(bytes); !keys.empty(); keys.remove_prefix(2))
                {
                    const auto required = parameter_word(keys);
                    while (available != binding.parameters.end() && available->key < required)
                    {
                        ++available;
                    }
                    if (required <= previous || available == binding.parameters.end() || available->key != required)
                    {
                        wire::malformed();
                    }
                    previous = required;
                }
                break;
            }
            case svc_key::alpn:
                read_alpn(bytes, [](std::string_view) {});
                break;
            case svc_key::no_default_alpn:
                if (!bytes.empty() || !find_parameter(binding, svc_key::alpn))
                {
                    wire::malformed();
                }
                break;
            case svc_key::port:
                if (bytes.size() != 2)
                {
                    wire::malformed();
                }
                break;
            case svc_key::ipv4hint:
                check_hint_size(bytes, 4);
                break;
            case svc_key::ech:
                check_ech(bytes);
                break;
            case svc_key::ipv6hint:
                check_hint_size(bytes, 16);
                break;
            case svc_key::invalid:
                wire::malformed();
            default:
                break;
        }
    }
}
} // namespace

std::string to_string(record_type type)
{
    switch (type)
    {
        case record_type::a:
            return "A";
        case record_type::ns:
            return "NS";
        case record_type::cname:
            return "CNAME";
        case record_type::soa:
            return "SOA";
        case record_type::ptr:
            return "PTR";
        case record_type::mx:
            return "MX";
        case record_type::txt:
            return "TXT";
        case record_type::aaaa:
            return "AAAA";
        case record_type::srv:
            return "SRV";
        case record_type::tlsa:
            return "TLSA";
        case record_type::svcb:
            return "SVCB";
        case record_type::https:
            return "HTTPS";
        case record_type::caa:
            return "CAA";
    }
    return "TYPE" + std::to_string(static_cast<std::uint16_t>(type));
}

std::vector<std::string> service_binding::alpn() const
{
    std::vector<std::string> ids;
    if (const auto* param = find_parameter(*this, svc_key::alpn))
    {
        read_alpn(as_string_view(param->value), [&ids](std::string_view id) { ids.emplace_back(id); });
    }
    return ids;
}

std::optional<std::uint16_t> service_binding::port() const
{
    if (const auto* param = find_parameter(*this, svc_key::port))
    {
        if (param->value.size() != 2)
        {
            wire::malformed();
        }
        return parameter_word(as_string_view(param->value));
    }
    return {};
}

std::vector<std::string> service_binding::ipv4hint() const
{
    return address_hints(*this, true);
}

std::vector<std::string> service_binding::ipv6hint() const
{
    return address_hints(*this, false);
}

std::optional<std::span<const std::byte>> service_binding::ech() const
{
    if (const auto* param = find_parameter(*this, svc_key::ech))
    {
        check_ech(as_string_view(param->value));
        return std::span<const std::byte>(param->value);
    }
    return {};
}

namespace wire
{
bool matches(const message& msg, const question& q, bool strict)
{
    return msg.id == q.id && msg.type == q.type && (strict ? msg.name == q.name : ascii::iequals(msg.name, q.name));
}

[[noreturn]] void malformed()
{
    throw std::system_error(10, error_category(), "malformed DNS message");
}

void append16(std::string& data, std::uint16_t value)
{
    data.push_back(static_cast<char>(value >> 8));
    data.push_back(static_cast<char>(value));
}

namespace
{
bool needs_escape(unsigned char ch)
{
    return ch == '.' || ch == '\\' || ch <= 32 || ch == 127;
}

void append_label(std::string& result, std::string_view label)
{
    if (!result.empty())
    {
        result += '.';
    }
    for (unsigned char ch : label)
    {
        if (needs_escape(ch))
        {
            result += '\\';
            result += static_cast<char>('0' + ch / 100);
            result += static_cast<char>('0' + ch / 10 % 10);
            result += static_cast<char>('0' + ch % 10);
        }
        else
        {
            result += static_cast<char>(ch);
        }
    }
}

std::string encode_name(std::string_view name, bool& absolute)
{
    std::string bytes(1, '\0');
    absolute = name == ".";
    if (absolute)
    {
        return bytes;
    }
    if (name.empty())
    {
        throw std::invalid_argument("invalid DNS name");
    }
    std::size_t label = 0;
    for (std::size_t i = 0; i < name.size(); ++i)
    {
        auto ch = static_cast<unsigned char>(name[i]);
        const auto length = bytes.size() - label - 1;
        if (ch == '.')
        {
            if (length == 0)
            {
                throw std::invalid_argument("empty DNS label");
            }
            absolute = i + 1 == name.size();
            bytes[label] = static_cast<char>(length);
            label = bytes.size();
            bytes += '\0';
            continue;
        }
        if (length == 63 || bytes.size() >= 254)
        {
            throw std::invalid_argument("DNS name or label exceeds the wire limit");
        }
        if (ch == '\\')
        {
            if (++i == name.size())
            {
                throw std::invalid_argument("incomplete DNS name escape");
            }
            ch = static_cast<unsigned char>(name[i]);
            if (ch >= '0' && ch <= '9')
            {
                const auto digits = name.substr(i, 3);
                unsigned value = 0;
                auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value);
                if (digits.size() != 3 || error != std::errc{} || end != digits.data() + 3 || value > 255)
                {
                    throw std::invalid_argument("invalid DNS name escape");
                }
                ch = static_cast<unsigned char>(value);
                i += 2;
            }
        }
        else if (needs_escape(ch))
        {
            throw std::invalid_argument("invalid DNS label");
        }
        bytes += static_cast<char>(ch);
    }
    if (!absolute)
    {
        bytes[label] = static_cast<char>(bytes.size() - label - 1);
        bytes += '\0';
    }
    return bytes;
}

std::string presentation(std::string_view labels)
{
    std::string result;
    while (labels.front() != '\0')
    {
        const auto length = static_cast<unsigned char>(labels.front());
        append_label(result, labels.substr(1, length));
        labels.remove_prefix(length + 1);
    }
    return result.empty() ? "." : result;
}
} // namespace

std::string normalize_name(std::string_view name)
{
    bool absolute = false;
    auto result = presentation(encode_name(name, absolute));
    if (absolute && result != ".")
    {
        result += '.';
    }
    return result;
}

special_domain classify_name(std::string_view name)
{
    std::string normalized;
    if (name.find('\\') != std::string_view::npos)
    {
        normalized = normalize_name(name);
        name = normalized;
    }
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    auto last = name.substr(name.find_last_of('.') + 1);
    if (ascii::iequals(last, "localhost"))
    {
        return special_domain::localhost;
    }
    return ascii::iequals(last, "onion") ? special_domain::onion : special_domain::ordinary;
}

void validate_name(std::string_view name)
{
    bool absolute = false;
    (void)encode_name(name, absolute);
}

question encode(std::string_view name, record_type type, bool randomize_case, bool edns)
{
    bool absolute = false;
    auto labels = encode_name(name, absolute);
    std::array<unsigned char, 34> entropy{};
    random_bytes(std::span(entropy).first(randomize_case ? entropy.size() : 2));
    question q{static_cast<std::uint16_t>(entropy[0] * 256 + entropy[1]), {}, type, {}, {}};
    if (randomize_case)
    {
        q.original_labels = labels;
        unsigned index = 0;
        for (auto& ch : labels)
        {
            // Label length octets cannot be ASCII letters.
            const auto lower = ascii::to_lower(ch);
            if (lower < 'a' || lower > 'z')
            {
                continue;
            }
            if (entropy[2 + index / 8] & (1u << (index % 8)))
            {
                ch ^= 0x20;
            }
            ++index;
        }
    }
    q.name = presentation(labels);
    append16(q.packet, q.id);
    q.packet.append("\x01\x00\x00\x01\x00\x00\x00\x00", 8);
    append16(q.packet, edns ? 1 : 0);
    q.packet += labels;
    append16(q.packet, static_cast<std::uint16_t>(type));
    append16(q.packet, 1);
    if (edns)
    {
        q.packet.append("\x00\x00\x29\x04\xd0\x00\x00\x00\x00\x00\x00", 11); // EDNS0, UDP size 1232
        q.opt_rdlength = q.packet.size() - 2;
    }
    return q;
}

namespace
{
std::string padded_packet(const question& q, bool keepalive)
{
    auto packet = q.packet;
    const auto at = q.opt_rdlength;
    if (at == 0)
    {
        return packet;
    }
    // Extend the RDATA of the final OPT record with the transport's EDNS options.
    constexpr std::size_t block_size = 128;
    constexpr std::size_t option_size = 4;
    const auto options = keepalive ? 2 * option_size : option_size;
    const auto padding = (block_size - (packet.size() + options) % block_size) % block_size;
    if (packet.size() + options + padding > 65535)
    {
        return packet;
    }
    const auto rdlength = static_cast<unsigned char>(packet[at]) * 256u + static_cast<unsigned char>(packet[at + 1]);
    const auto extended = static_cast<std::uint16_t>(rdlength + options + padding);
    packet[at] = static_cast<char>(extended >> 8);
    packet[at + 1] = static_cast<char>(extended);
    if (keepalive)
    {
        append16(packet, 11);
        append16(packet, 0);
    }
    append16(packet, 12);
    append16(packet, static_cast<std::uint16_t>(padding));
    packet.append(padding, '\0');
    return packet;
}
} // namespace

std::string dot_packet(const question& q)
{
    // An application's message may carry its own keepalive option.
    return padded_packet(q, !q.raw);
}

question encrypted_question(const question& q)
{
    question query{0, q.name, q.type, padded_packet(q, false), q.original_labels, q.raw, q.opt_rdlength};
    query.packet[0] = query.packet[1] = 0;
    if (q.opt_rdlength != 0)
    {
        // These transports accept full-size messages. Some peers still use the advertised
        // UDP payload size to cap replies on encrypted transports.
        const auto udp_size = q.opt_rdlength - 6;
        query.packet[udp_size] = query.packet[udp_size + 1] = static_cast<char>(0xff);
    }
    return query;
}

namespace
{
struct reader
{
    std::string_view packet;
    std::span<std::uint16_t> names;
    std::size_t pos, end;
    std::string_view original_labels;

    std::string_view take(std::size_t n)
    {
        if (n > end - pos)
        {
            malformed();
        }
        auto bytes = packet.substr(pos, n);
        pos += n;
        return bytes;
    }

    unsigned byte()
    {
        return static_cast<unsigned char>(take(1)[0]);
    }

    std::uint16_t u16()
    {
        auto high = byte();
        return static_cast<std::uint16_t>((high << 8) | byte());
    }

    std::uint32_t u32()
    {
        auto high = static_cast<std::uint32_t>(u16());
        return (high << 16) | u16();
    }

    std::string name(bool compression = true)
    {
        auto cursor = *this;
        bool indirect = false;
        std::string result;
        std::size_t expanded = 1;
        while (true)
        {
            auto start = cursor.pos;
            auto n = cursor.byte();
            if ((n & 0xc0) == 0xc0)
            {
                auto target = ((n & 63) << 8) | cursor.byte();
                if (!compression || target >= start || target >= names.size() || names[target] == 0)
                {
                    malformed();
                }
                if (!indirect)
                {
                    pos = cursor.pos;
                    if (start < names.size())
                    {
                        // Resolve chains of pointers once when visiting their physical offsets.
                        names[start] = names[target];
                    }
                }
                indirect = true;
                // Each referenced suffix must finish before the pointer that refers to it.
                cursor.end = start;
                cursor.pos = names[target];
                continue;
            }
            if (n > 63)
            {
                malformed();
            }
            if (!indirect && start < names.size())
            {
                names[start] = static_cast<std::uint16_t>(start);
            }
            if (!n)
            {
                break;
            }
            expanded += n + 1;
            if (expanded > 255)
            {
                malformed();
            }
            auto label = cursor.take(n);
            if (indirect && start >= 12 && start - 12 < original_labels.size())
            {
                label = original_labels.substr(start - 12 + 1, n);
            }
            append_label(result, label);
        }
        if (!indirect)
        {
            pos = cursor.pos;
        }
        return result.empty() ? "." : result;
    }
};

void decode_opaque(reader& r, record& rr, bool retain)
{
    const auto start = r.pos;
    const auto type = static_cast<std::uint16_t>(rr.type);
    if ((type >= 3 && type <= 4) || (type >= 7 && type <= 9) || type == 14)
    {
        // Later names may refer to the labels of MD, MF, MB, MG, MR and MINFO (RFC 1035).
        (void)r.name();
        if (type == 14)
        {
            (void)r.name();
        }
    }
    else
    {
        r.pos = r.end;
    }
    if (retain)
    {
        const auto value = as_bytes(r.packet.substr(start, r.pos - start));
        rr.extension = std::make_shared<const record::extended_data>(
            std::in_place_type<std::vector<std::byte>>,
            value.begin(),
            value.end()
        );
    }
}

// Index compressed names in every section, but retain extended data only for answers.
// The authority section needs the SOA MINIMUM even when the record itself is discarded.
std::optional<std::uint32_t> decode_data(reader& r, record& rr, bool retain)
{
    std::optional<std::uint32_t> minimum;
    switch (rr.type)
    {
        case record_type::a:
        case record_type::aaaa:
        {
            bool ipv4 = rr.type == record_type::a;
            rr.data = address_text(r.take(ipv4 ? 4 : 16), ipv4);
            break;
        }
        case record_type::ptr:
        case record_type::cname:
            rr.data = r.name();
            break;
        case record_type::ns:
        {
            name_server ns{r.name()};
            if (retain)
            {
                rr.extension = std::make_shared<const record::extended_data>(std::move(ns));
            }
            break;
        }
        case record_type::soa:
        {
            start_of_authority soa{r.name(), r.name(), r.u32(), r.u32(), r.u32(), r.u32(), r.u32()};
            minimum = soa.minimum;
            if (retain)
            {
                rr.extension = std::make_shared<const record::extended_data>(std::move(soa));
            }
            break;
        }
        case record_type::caa:
        {
            const auto flags = static_cast<std::uint8_t>(r.byte());
            const auto tag = r.take(r.byte());
            if (tag.empty()
                || !std::all_of(
                    tag.begin(),
                    tag.end(),
                    [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
                ))
            {
                malformed();
            }
            const auto value = as_bytes(r.take(r.end - r.pos));
            if (retain)
            {
                rr.extension = std::make_shared<const record::extended_data>(
                    caa_property{flags, std::string(tag), {value.begin(), value.end()}}
                );
            }
            break;
        }
        case record_type::tlsa:
        {
            const auto usage = static_cast<std::uint8_t>(r.byte());
            const auto selector = static_cast<std::uint8_t>(r.byte());
            const auto matching = static_cast<std::uint8_t>(r.byte());
            const auto value = as_bytes(r.take(r.end - r.pos));
            if (value.empty())
            {
                malformed();
            }
            if (retain)
            {
                rr.extension = std::make_shared<const record::extended_data>(
                    tls_association{usage, selector, matching, {value.begin(), value.end()}}
                );
            }
            break;
        }
        case record_type::mx:
            rr.data = mail_exchange{r.u16(), r.name()};
            break;
        case record_type::srv:
            rr.data = service_location{r.u16(), r.u16(), r.u16(), r.name()};
            break;
        case record_type::txt:
        {
            auto& strings = rr.data.emplace<std::vector<std::vector<std::byte>>>();
            do
            {
                const auto value = as_bytes(r.take(r.byte()));
                strings.emplace_back(value.begin(), value.end());
            } while (r.pos < r.end);
            break;
        }
        case record_type::svcb:
        case record_type::https:
        {
            service_binding binding{r.u16(), r.name(false), {}};
            if (binding.priority == 0)
            {
                r.pos = r.end; // AliasMode recipients ignore all SvcParams.
            }
            while (r.pos < r.end)
            {
                auto key = r.u16();
                if (!binding.parameters.empty() && binding.parameters.back().key >= key)
                {
                    malformed();
                }
                const auto value = as_bytes(r.take(r.u16()));
                binding.parameters.push_back({key, {value.begin(), value.end()}});
            }
            validate_parameters(binding);
            rr.data = std::move(binding);
            break;
        }
        default:
            decode_opaque(r, rr, retain);
            break;
    }
    if (r.pos != r.end)
    {
        malformed();
    }
    return minimum;
}

bool decode_into(message& m, std::string_view packet, const question* expected, bool strict, bool truncated)
{
    if (packet.size() > 65535)
    {
        malformed();
    }
    if (packet.size() < 12)
    {
        return false;
    }
    std::vector<std::uint16_t> names(std::min<std::size_t>(packet.size(), 0x4000));
    reader r{packet, names, 0, packet.size(), {}};
    m.id = r.u16();
    m.flags = r.u16();
    m.rcode = m.flags & 15;
    const bool raw = expected && expected->raw;
    const auto questions = r.u16();
    // A FORMERR or NOTIMP may omit the question; an application's exchange matches it by ID.
    const bool echoless = raw && questions == 0 && (m.rcode == 1 || m.rcode == 4) && m.id == expected->id;
    if (!(m.flags & 0x8000) || (m.flags & 0x7840) || (questions != 1 && !echoless))
    {
        return false;
    }
    const unsigned counts[] = {r.u16(), r.u16(), r.u16()};
    if (echoless)
    {
        m.name = expected->name;
        m.type = expected->type;
    }
    else
    {
        try
        {
            m.name = r.name();
            m.type = static_cast<record_type>(r.u16());
            if (r.u16() != 1 || (expected && !matches(m, *expected, strict)))
            {
                return false;
            }
        }
        catch (const std::system_error&)
        {
            return false; // An incomplete echo cannot identify the pending question.
        }
    }
    if (expected)
    {
        r.original_labels = expected->original_labels;
    }
    if (truncated)
    {
        m.flags |= 0x0200;
    }
    if (m.flags & 0x0200)
    {
        return true; // A truncated RR may end mid-field.
    }
    for (unsigned section = 0; section < 3; ++section)
    {
        for (unsigned i = 0; i < counts[section]; ++i)
        {
            const auto owner_start = r.pos;
            auto owner = r.name();
            auto type = r.u16();
            auto klass = r.u16();
            auto ttl = r.u32();
            auto size = r.u16();
            reader data{packet, names, r.pos, r.pos + size, r.original_labels};
            r.take(size);
            if (type == 41)
            {
                if (m.extension || section != 2 || packet[owner_start] != '\0')
                {
                    malformed();
                }
                m.extension = message::edns{
                    std::max<std::uint16_t>(klass, 512),
                    static_cast<std::uint8_t>(ttl >> 16),
                    static_cast<std::uint16_t>(ttl),
                    {}
                };
                m.rcode |= (ttl >> 24) << 4;
                while (data.pos < data.end)
                {
                    const auto code = data.u16();
                    const auto length = data.u16();
                    if (code == 11)
                    {
                        m.extension->has_keepalive = true;
                    }
                    if (code == 11 && length == 2 && m.extension->version == 0)
                    {
                        m.extension->keepalive = data.u16();
                    }
                    else
                    {
                        data.take(length);
                    }
                }
                continue;
            }
            if (klass != 1)
            {
                continue;
            }
            if (ttl > 0x7fffffff)
            {
                ttl = 0;
            }
            const auto data_start = data.pos;
            try
            {
                record rr{std::move(owner), static_cast<record_type>(type), std::chrono::seconds(ttl), {}};
                const bool retain = section == 0;
                const auto minimum = decode_data(data, rr, retain);
                if (retain)
                {
                    m.records.push_back(std::move(rr));
                }
                else if (section == 1 && minimum)
                {
                    m.negative.push_back({std::move(rr.owner), std::min(ttl, *minimum)});
                }
            }
            catch (const std::system_error&)
            {
                // An application's exchange returns the reply as it is: only its structure must hold.
                if (!raw && section == 0 && (type == static_cast<unsigned>(m.type) || type == 5))
                {
                    throw;
                }
                // RDLENGTH was checked before decoding. Discard any labels tentatively indexed in this RDATA.
                const auto indexed_end = std::min(names.size(), data.end);
                if (data_start < indexed_end)
                {
                    std::fill_n(names.data() + data_start, indexed_end - data_start, 0);
                }
            }
        }
    }
    if (r.pos != r.end)
    {
        malformed();
    }
    return true;
}
} // namespace

std::optional<std::string> mdns_address(std::string_view packet, const question& expected)
{
    if (packet.size() < 12 || packet.size() > 9000
        || (expected.type != record_type::a && expected.type != record_type::aaaa))
    {
        return {};
    }
    try
    {
        std::vector<std::uint16_t> names(packet.size());
        reader r{packet, names, 0, packet.size(), {}};
        if (r.u16() != 0 || (r.u16() & 0xfa0f) != 0x8000)
        {
            return {};
        }
        const unsigned questions = r.u16();
        const unsigned answers = r.u16();
        const unsigned authority = r.u16();
        const unsigned additional = r.u16();
        if (questions > 4 || answers + authority + additional > 128)
        {
            return {};
        }
        for (unsigned i = 0; i < questions; ++i)
        {
            (void)r.name();
            r.take(4);
        }
        std::optional<std::string> result;
        for (unsigned i = 0; i < answers + authority + additional; ++i)
        {
            const auto owner = r.name();
            const auto type = static_cast<record_type>(r.u16());
            const auto klass = r.u16() & 0x7fff;
            const auto ttl = r.u32();
            const auto data = r.take(r.u16());
            if (i >= answers || type != expected.type || klass != 1 || !ttl || !ascii::iequals(owner, expected.name))
            {
                continue;
            }
            const bool ipv4 = type == record_type::a;
            if (data.size() != (ipv4 ? 4u : 16u))
            {
                return {};
            }
            const auto address = address_text(data, ipv4);
            if (result && *result != address)
            {
                return {};
            }
            result = address;
        }
        return r.pos == r.end ? result : std::nullopt;
    }
    catch (const std::system_error&)
    {
        return {};
    }
}

message decode(std::string_view packet)
{
    message result{};
    if (!decode_into(result, packet, nullptr, false, false))
    {
        malformed();
    }
    return result;
}

std::optional<message> decode_reply(std::string_view packet, const question& expected, bool strict, bool truncated)
{
    message result{};
    if (!decode_into(result, packet, &expected, strict, truncated))
    {
        return {};
    }
    if (expected.raw)
    {
        result.packet = std::string(packet);
        if (truncated)
        {
            // Cut short by the receive buffer: say so to the application.
            result.packet[2] = static_cast<char>(result.packet[2] | 0x02);
        }
    }
    return result;
}

namespace
{
[[noreturn]] void invalid_query()
{
    throw std::invalid_argument("DNS exchange requires a query message with one IN question and no zone transfer");
}
} // namespace

question parse_query(std::string_view packet)
{
    if (packet.size() < 12 || packet.size() > 65535)
    {
        invalid_query();
    }
    std::vector<std::uint16_t> names(std::min<std::size_t>(packet.size(), 0x4000));
    reader r{packet, names, 0, packet.size(), {}};
    question q{0, {}, record_type::a, {}, {}};
    try
    {
        q.id = r.u16();
        const auto flags = r.u16();
        if ((flags & 0x8000) || (flags & 0x7800) || r.u16() != 1)
        {
            invalid_query();
        }
        const unsigned counts[] = {r.u16(), r.u16(), r.u16()};
        q.name = r.name();
        const auto qtype = r.u16();
        q.type = static_cast<record_type>(qtype);
        // Zone transfers (IXFR 251, AXFR 252) answer with a stream of messages, not one reply.
        if (r.u16() != 1 || qtype == 251 || qtype == 252)
        {
            invalid_query();
        }
        bool extension = false;
        for (unsigned section = 0; section < 3; ++section)
        {
            for (unsigned i = 0; i < counts[section]; ++i)
            {
                const auto owner_start = r.pos;
                (void)r.name();
                const auto type = r.u16();
                (void)r.u16();
                (void)r.u32();
                const auto rdlength = r.pos;
                reader data{packet, names, r.pos + 2, 0, {}};
                data.end = data.pos + r.u16();
                r.take(data.end - data.pos);
                q.opt_rdlength = 0;
                if (type != 41)
                {
                    continue;
                }
                if (extension || section != 2 || packet[owner_start] != '\0')
                {
                    invalid_query();
                }
                extension = true;
                bool padded = false;
                while (data.pos < data.end)
                {
                    padded |= data.u16() == 12;
                    data.take(data.u16());
                }
                if (!padded)
                {
                    q.opt_rdlength = rdlength;
                }
            }
        }
        if (r.pos != r.end)
        {
            invalid_query();
        }
    }
    catch (const std::system_error&)
    {
        invalid_query();
    }
    q.packet = std::string(packet);
    q.raw = true;
    return q;
}
} // namespace wire
} // namespace pace::dns
