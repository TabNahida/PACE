#include "dns/wire.hpp"

#include <pace/dns/resolver.hpp>
#include <pace/runtime/ascii.hpp>
#include "net/socket_address.hpp"
#include "runtime/random_bytes.hpp"

#include <algorithm>
#include <array>

namespace pace::dns::wire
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

void validate_name(std::string_view name)
{
    if (name == ".")
    {
        return;
    }
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    if (name.empty() || name.size() > 253 || name.ends_with('.'))
    {
        throw std::invalid_argument("invalid DNS name");
    }
    while (!name.empty())
    {
        auto dot = name.find('.');
        auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63
            || std::any_of(
                label.begin(),
                label.end(),
                [](unsigned char ch) { return ch <= 32 || ch == 127 || ch == '\\'; }
            ))
        {
            throw std::invalid_argument("invalid DNS label");
        }
        if (dot == name.npos)
        {
            break;
        }
        name.remove_prefix(dot + 1);
    }
}

question encode(std::string name, record_type type, bool randomize_case)
{
    validate_name(name);
    if (name.size() > 1 && name.ends_with('.'))
    {
        name.pop_back();
    }
    std::array<unsigned char, 34> entropy{};
    random_bytes(std::span(entropy).first(randomize_case ? entropy.size() : 2));
    question q{static_cast<std::uint16_t>(entropy[0] * 256 + entropy[1]), std::move(name), type, {}};
    if (randomize_case)
    {
        unsigned index = 0;
        for (auto& ch : q.name)
        {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')))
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
    append16(q.packet, q.id);
    q.packet.append("\x01\x00\x00\x01\x00\x00\x00\x00\x00\x01", 10);
    std::string_view remaining(q.name);
    while (!remaining.empty() && remaining != ".")
    {
        auto dot = remaining.find('.');
        auto label = remaining.substr(0, dot);
        q.packet.push_back(static_cast<char>(label.size()));
        q.packet += label;
        if (dot == remaining.npos)
        {
            break;
        }
        remaining.remove_prefix(dot + 1);
    }
    q.packet.push_back(0);
    append16(q.packet, static_cast<std::uint16_t>(type));
    append16(q.packet, 1);
    q.packet.append("\x00\x00\x29\x04\xd0\x00\x00\x00\x00\x00\x00", 11); // EDNS0, UDP size 1232
    return q;
}

namespace
{
struct reader
{
    std::string_view packet;
    std::size_t pos, end;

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
        unsigned jumps = 0;
        std::string result;
        std::size_t expanded = 1;
        while (true)
        {
            auto start = cursor.pos;
            auto n = cursor.byte();
            if ((n & 0xc0) == 0xc0)
            {
                auto target = ((n & 63) << 8) | cursor.byte();
                if (++jumps > 128 || !compression || target < 12 || target >= start)
                {
                    malformed();
                }
                if (!indirect)
                {
                    pos = cursor.pos;
                }
                indirect = true;
                // Each referenced suffix must finish before the pointer that refers to it.
                cursor.end = start;
                cursor.pos = target;
                continue;
            }
            if (n > 63)
            {
                malformed();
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
            if (!result.empty())
            {
                result += '.';
            }
            for (unsigned char ch : cursor.take(n))
            {
                if (ch == '.' || ch == '\\' || ch <= 32 || ch == 127)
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
        if (!indirect)
        {
            pos = cursor.pos;
        }
        return result.empty() ? "." : result;
    }
};

void decode_data(reader& r, record& rr)
{
    switch (rr.type)
    {
        case record_type::a:
        case record_type::aaaa:
        {
            bool ipv4 = rr.type == record_type::a;
            auto bytes = r.take(ipv4 ? 4 : 16);
            char text[INET6_ADDRSTRLEN]{};
            if (!inet_ntop(ipv4 ? AF_INET : AF_INET6, bytes.data(), text, sizeof(text)))
            {
                malformed();
            }
            rr.data = std::string(text);
            break;
        }
        case record_type::ptr:
        case record_type::cname:
            rr.data = r.name();
            break;
        case record_type::mx:
            rr.data = mail_exchange{r.u16(), r.name()};
            break;
        case record_type::srv:
            rr.data = service_location{r.u16(), r.u16(), r.u16(), r.name(false)};
            break;
        case record_type::txt:
        {
            auto& text = rr.data.emplace<std::vector<std::string>>();
            do
            {
                text.emplace_back(r.take(r.byte()));
            } while (r.pos < r.end);
            break;
        }
        case record_type::svcb:
        case record_type::https:
        {
            service_binding binding{r.u16(), r.name(false), {}};
            while (r.pos < r.end)
            {
                auto key = r.u16();
                if (!binding.parameters.empty() && binding.parameters.back().key >= key)
                {
                    malformed();
                }
                binding.parameters.push_back({key, std::string(r.take(r.u16()))});
            }
            rr.data = std::move(binding);
            break;
        }
        default:
            r.pos = r.end;
            break;
    }
    if (r.pos != r.end)
    {
        malformed();
    }
}
} // namespace

message decode(std::string_view packet)
{
    if (packet.size() > 65535)
    {
        malformed();
    }
    reader r{packet, 0, packet.size()};
    message m{};
    m.id = r.u16();
    m.flags = r.u16();
    m.rcode = m.flags & 15;
    if (!(m.flags & 0x8000) || (m.flags & 0x7840) || r.u16() != 1)
    {
        malformed();
    }
    const unsigned counts[] = {r.u16(), r.u16(), r.u16()};
    m.name = r.name();
    m.type = static_cast<record_type>(r.u16());
    if (r.u16() != 1)
    {
        malformed();
    }
    if (m.flags & 0x0200)
    {
        return m; // A truncated RR may end mid-field.
    }
    bool opt = false;
    for (unsigned section = 0; section < 3; ++section)
    {
        for (unsigned i = 0; i < counts[section]; ++i)
        {
            auto owner = r.name();
            auto type = r.u16();
            auto klass = r.u16();
            auto ttl = r.u32();
            auto size = r.u16();
            reader data{packet, r.pos, r.pos + size};
            r.take(size);
            if (type == 41)
            {
                if (opt || section != 2 || owner != "." || ((ttl >> 16) & 255))
                {
                    malformed();
                }
                opt = true;
                m.rcode |= (ttl >> 24) << 4;
                while (data.pos < data.end)
                {
                    (void)data.u16();
                    data.take(data.u16());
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
            if (type == 6 && section == 1)
            {
                (void)data.name();
                (void)data.name();
                data.take(16);
                m.negative.push_back({std::move(owner), std::min(ttl, data.u32())});
                if (data.pos != data.end)
                {
                    malformed();
                }
            }
            else if (section == 0)
            {
                record rr{std::move(owner), static_cast<record_type>(type), ttl, {}};
                decode_data(data, rr);
                m.records.push_back(std::move(rr));
            }
        }
    }
    if (r.pos != r.end)
    {
        malformed();
    }
    return m;
}
} // namespace pace::dns::wire
