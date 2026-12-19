#include "webrtc/dtls.hpp"

#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include "tls/wire.hpp"

#include <algorithm>
#include <bitset>
#include <system_error>

namespace pace::webrtc
{
namespace
{
using tls::wire::reader;
using tls::wire::reject;

dtls_client_hello decode(std::span<const std::byte> body)
{
    reader input(body);
    if (input.integer(2) != 0xfefd)
    {
        reject("expected DTLS 1.2 ClientHello");
    }
    input.take(32); // Random
    if (input.vector(1).size() > 32 || !input.vector(1).empty())
    {
        reject("invalid initial DTLS session ID or cookie");
    }
    dtls_client_hello result;
    reader suites(input.vector(2));
    if (suites.empty() || suites.remaining() % 2)
    {
        reject("invalid DTLS cipher suite vector");
    }
    while (!suites.empty())
    {
        result.cipher_suites.push_back(static_cast<std::uint16_t>(suites.integer(2)));
    }
    const auto compression = input.vector(1);
    if (std::ranges::find(compression, std::byte{}) == compression.end())
    {
        reject("missing DTLS null compression");
    }
    if (!input.empty())
    {
        std::bitset<65536> seen;
        reader extensions(input.vector(2));
        while (!extensions.empty())
        {
            const auto kind = static_cast<std::uint16_t>(extensions.integer(2));
            if (seen.test(kind))
            {
                reject("duplicate DTLS extension");
            }
            seen.set(kind);
            extensions.vector(2);
            result.extensions.push_back(kind);
        }
    }
    input.end();
    return result;
}
} // namespace

void detail::handshake_message::add(
    unsigned kind,
    std::size_t length,
    std::size_t offset,
    std::span<const std::byte> part
)
{
    if (!kind || length > tls::wire::hello_size_limit || offset > length || part.size() > length - offset
        || (length && part.empty()))
    {
        reject("invalid DTLS handshake fragment");
    }
    if (!type)
    {
        type = kind;
        body.resize(length);
        present.resize(length);
    }
    if (kind != type || body.size() != length)
    {
        reject("changed DTLS handshake header");
    }
    for (std::size_t i = 0; i < part.size(); ++i)
    {
        const auto pos = offset + i;
        if (!present[pos])
        {
            body[pos] = part[i];
            present[pos] = true;
            ++received;
        }
        else if (body[pos] != part[i])
        {
            reject("conflicting DTLS handshake fragments");
        }
    }
}

std::optional<dtls_client_hello> detail::hello_assembler::push(std::span<const std::byte> datagram)
{
    reader records(datagram);
    while (!records.empty())
    {
        const auto type = records.integer(1);
        const auto version = records.integer(2);
        const auto epoch = records.integer(2);
        records.take(6); // Record sequence and handshake message sequence are independent.
        reader record(records.vector(2));
        if (type != 22 || (version != 0xfeff && version != 0xfefd) || epoch != 0 || record.empty()
            || record.remaining() > 16384)
        {
            reject("invalid DTLS first flight record");
        }
        while (!record.empty())
        {
            const auto message = record.integer(1);
            const auto length = record.integer(3);
            const auto sequence = record.integer(2);
            const auto offset = record.integer(3);
            const auto bytes = record.vector(3);
            if (message != 1 || sequence != 0 || ++fragments_ > 256)
            {
                reject("invalid DTLS ClientHello fragment");
            }
            hello_.add(message, length, offset, bytes);
        }
    }
    if (!hello_.complete())
    {
        return {};
    }
    auto hello = decode(hello_.body);
    hello.fragments = fragments_;
    return hello;
}

task<dtls_client_hello> receive_client_hello(udp_session& session, std::chrono::milliseconds timeout)
{
    if (timeout.count() <= 0 || timeout > std::chrono::seconds(60))
    {
        throw std::invalid_argument("invalid DTLS hello timeout");
    }
    const auto until = deadline::after(timeout);
    detail::hello_assembler assembler;
    for (;;)
    {
        auto packet = co_await with_deadline(until, session.receive());
        if (!packet)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_aborted), "ICE session closed");
        }
        if (auto hello = assembler.push(*packet))
        {
            co_return std::move(*hello);
        }
    }
}

std::string certificate_fingerprint(std::span<const std::byte> leaf_der)
{
    if (leaf_der.empty())
    {
        throw std::invalid_argument("missing DTLS certificate");
    }
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string value;
    value.reserve(95);
    for (auto byte : crypto::digest(crypto::hash::sha256, leaf_der))
    {
        if (!value.empty())
        {
            value += ':';
        }
        const auto n = std::to_integer<unsigned>(byte);
        value += hex[n >> 4];
        value += hex[n & 15];
    }
    return value;
}

bool matches_fingerprint(const data_description& peer, std::span<const std::byte> leaf_der)
{
    return ascii::iequals(peer.fingerprint, certificate_fingerprint(leaf_der));
}
} // namespace pace::webrtc
