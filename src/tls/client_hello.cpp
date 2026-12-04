#include <pace/net/buffer.hpp>
#include <pace/tls/client_hello.hpp>

#include <bitset>
#include <stdexcept>
#include <string>

namespace pace::tls
{
namespace
{
struct hello_fields
{
    std::string_view bytes;

    std::string_view take(std::size_t size)
    {
        if (size > bytes.size())
        {
            throw std::invalid_argument("truncated TLS ClientHello field");
        }
        const auto field = bytes.substr(0, size);
        bytes.remove_prefix(size);
        return field;
    }

    std::uint16_t u8()
    {
        return static_cast<unsigned char>(take(1).front());
    }

    std::uint16_t u16()
    {
        const auto field = take(2);
        return static_cast<std::uint16_t>(
            (static_cast<unsigned char>(field[0]) << 8) | static_cast<unsigned char>(field[1])
        );
    }

    hello_fields vector(unsigned width)
    {
        return {take(width == 1 ? u8() : u16())};
    }

    hello_fields list(unsigned width)
    {
        auto values = vector(width);
        if (!bytes.empty())
        {
            throw std::invalid_argument("trailing bytes in TLS ClientHello extension");
        }
        return values;
    }
};

void parse_extension(client_hello& hello, std::uint16_t type, hello_fields value)
{
    switch (type)
    {
        case 0: // server_name
        {
            auto names = value.list(2);
            const auto type = names.u8();
            const auto name = names.take(names.u16());
            if (type != 0 || !names.bytes.empty() || name.empty() || name.find('\0') != std::string_view::npos)
            {
                throw std::invalid_argument("invalid TLS ClientHello server name");
            }
            hello.server_name = name;
            break;
        }
        case 16: // application_layer_protocol_negotiation
        {
            auto protocols = value.list(2);
            do
            {
                const auto name = protocols.take(protocols.u8());
                if (name.empty())
                {
                    throw std::invalid_argument("empty TLS ClientHello ALPN name");
                }
                hello.alpn_protocols.push_back(name);
            } while (!protocols.bytes.empty());
            break;
        }
        case 43: // supported_versions
        {
            auto versions = value.list(1);
            do
            {
                hello.supported_versions.push_back(versions.u16());
            } while (!versions.bytes.empty());
            break;
        }
        case 51: // key_share
        {
            auto shares = value.list(2);
            while (!shares.bytes.empty())
            {
                const auto group = shares.u16();
                const auto key = shares.take(shares.u16());
                if (key.empty())
                {
                    throw std::invalid_argument("empty TLS ClientHello key share");
                }
                hello.key_shares.push_back({group, as_bytes(key)});
            }
            break;
        }
        default: // Other extensions are not reported.
            break;
    }
}
} // namespace

client_hello parse_client_hello(std::span<const std::byte> message)
{
    hello_fields fields{as_string_view(message)};
    if (fields.u8() != 1)
    {
        throw std::invalid_argument("expected TLS ClientHello");
    }
    const auto high = fields.u8();
    const auto size = (static_cast<std::size_t>(high) << 16) | fields.u16();
    if (size != fields.bytes.size())
    {
        throw std::invalid_argument("invalid TLS ClientHello length");
    }
    client_hello hello{};
    hello.raw_message = message;
    hello.legacy_version = fields.u16();
    fields.take(32);
    hello.session_id = as_bytes(fields.vector(1).bytes);
    auto ciphers = fields.vector(2);
    if (hello.session_id.size() > 32 || ciphers.bytes.empty())
    {
        throw std::invalid_argument("invalid TLS ClientHello session or cipher list");
    }
    while (!ciphers.bytes.empty())
    {
        hello.cipher_suites.push_back(ciphers.u16());
    }
    auto compression = fields.vector(1);
    if (compression.bytes.empty())
    {
        throw std::invalid_argument("missing TLS compression methods");
    }
    if (!fields.bytes.empty())
    {
        auto extensions = fields.list(2);
        std::bitset<65536> seen;
        while (!extensions.bytes.empty())
        {
            const auto type = extensions.u16();
            if (seen.test(type))
            {
                throw std::invalid_argument("duplicate TLS extension");
            }
            seen.set(type);
            parse_extension(hello, type, extensions.vector(2));
        }
    }
    return hello;
}
} // namespace pace::tls
