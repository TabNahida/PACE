#pragma once
#include "tls/wire.hpp"

#include <algorithm>
#include <string>
#include <system_error>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/x509v3.h>

namespace pace::tls::wire
{
inline bool equal(bytes a, bytes b)
{
    return a.size() == b.size() && (a.empty() || CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0);
}

inline std::uint16_t record_limit(bytes value, std::uint16_t maximum, bool server)
{
    reader in(value);
    auto n = in.integer(2);
    in.end();
    if (n < 64 || (!server && n > maximum))
    {
        reject("invalid TLS record_size_limit");
    }
    return static_cast<std::uint16_t>(std::min<unsigned>(n, maximum));
}

inline void offer_record_limit(buffer& extensions, std::uint16_t limit)
{
    if (limit)
    {
        buffer value;
        integer(value, 2, limit);
        extension(extensions, 28, value);
    }
}

inline void validate_record_limit(std::uint16_t limit)
{
    if (limit && (limit < 64 || limit > 16385))
    {
        throw std::invalid_argument("invalid TLS record_size_limit");
    }
}

inline bool ip_address(const std::string& name)
{
    auto* ip = a2i_IPADDRESS(name.c_str());
    const bool result = ip != nullptr;
    ASN1_OCTET_STRING_free(ip);
    return result;
}

inline std::vector<std::uint16_t> list16(bytes value)
{
    reader list(value);
    std::vector<std::uint16_t> result;
    if (list.empty())
    {
        reject("empty TLS algorithm list");
    }
    while (!list.empty())
    {
        result.push_back(static_cast<std::uint16_t>(list.integer(2)));
    }
    return result;
}

template <typename Range, typename T>
bool contains(const Range& values, const T& element)
{
    return std::ranges::find(values, element) != std::ranges::end(values);
}

inline std::vector<std::string> protocols(bytes value)
{
    reader field(value);
    reader items(field.vector(2));
    field.end();
    std::vector<std::string> result;
    while (!items.empty())
    {
        auto name = items.vector(1);
        if (name.empty())
        {
            reject("empty ALPN name");
        }
        result.emplace_back(reinterpret_cast<const char*>(name.data()), name.size());
    }
    if (result.empty())
    {
        reject("empty ALPN list");
    }
    return result;
}

inline void alpn_extension(buffer& extensions, const std::vector<std::string>& protocols)
{
    if (protocols.empty())
    {
        return;
    }
    buffer names;
    for (const auto& protocol : protocols)
    {
        vector(names, 1, text(protocol));
    }
    buffer list;
    vector(list, 2, names);
    extension(extensions, 16, list);
}

// `grease`, when nonzero, is sent first as an RFC 8701 value that peers must ignore.
void algorithm_extension(buffer& extensions, std::uint16_t type, const auto& algorithms, std::uint16_t grease = 0)
{
    buffer values;
    if (grease)
    {
        integer(values, 2, grease);
    }
    for (auto id : algorithms)
    {
        integer(values, 2, static_cast<std::uint16_t>(id));
    }
    buffer list;
    vector(list, 2, values);
    extension(extensions, type, list);
}

// Runs a key agreement with a peer's share. The provider reports an invalid share (not on the curve, low order, of
// the wrong length) as std::system_error(protocol_error); RFC 8446 section 4.2.8 makes that illegal_parameter.
template <class Agreement>
auto with_peer_share(Agreement&& agreement)
{
    try
    {
        return std::forward<Agreement>(agreement)();
    }
    catch (const protocol_error&)
    {
        throw;
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::protocol_error)
        {
            throw;
        }
        reject("invalid TLS key share", alert_description::illegal_parameter);
    }
}

inline buffer framed(std::uint8_t type, bytes body)
{
    auto message = buffer_of(type);
    vector(message, 3, body);
    return message;
}
} // namespace pace::tls::wire
