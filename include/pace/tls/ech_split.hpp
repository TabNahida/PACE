#pragma once

#ifdef PACE_HAS_NATIVE_TLS
#include <pace/net/relay.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/native_stream.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace pace::tls
{
/// Where a split-mode ECH frontend sends a connection.
struct ech_route
{
    /// The ClientHelloInner's server name after a successful decryption, otherwise the outer one: the public
    /// name for a client whose ECH configuration is stale, or the real name for a client without ECH.
    std::string server_name;
    /// True when the frontend decrypted the ClientHello and forwards ClientHelloInner. A backend for a false
    /// route sees the original ClientHello; serving the public name there lets the client receive retry_configs.
    bool ech_accepted = false;
};

/// Implementation support for serve_ech_frontend. Not part of the API.
struct ech_split_access
{
    // RFC 8446 section 4.1.3: the ServerHello.random of a HelloRetryRequest.
    static constexpr std::array<std::uint8_t, 32> retry_random{0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11,
                                                               0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
                                                               0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e,
                                                               0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};

    // A handshake message as plaintext handshake records of at most 2^14 bytes.
    static crypto::buffer records(crypto::bytes message)
    {
        crypto::buffer out;
        while (!message.empty())
        {
            const auto size = std::min<std::size_t>(message.size(), 16384);
            out.insert(
                out.end(),
                {22, 3, 3, static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size & 0xff)}
            );
            out.insert(out.end(), message.begin(), message.begin() + static_cast<std::ptrdiff_t>(size));
            message = message.subspan(size);
        }
        return out;
    }

    static std::string text(crypto::bytes value)
    {
        return {reinterpret_cast<const char*>(value.data()), value.size()};
    }
};

/// Reads one plaintext record from `from`, writes it unchanged to `to` and returns it.
template <byte_stream From, byte_stream To>
task<crypto::buffer> forward_tls_record(From& from, To& to)
{
    crypto::buffer record(5);
    co_await pace::read_exact(from, std::as_writable_bytes(std::span(record)));
    const auto size = (std::size_t{record[3]} << 8) | record[4];
    if (record[1] != 3 || size == 0 || size > 16384 + 256)
    {
        throw std::invalid_argument("invalid TLS record from the ECH backend");
    }
    record.resize(5 + size);
    co_await pace::read_exact(from, std::as_writable_bytes(std::span(record).subspan(5)));
    co_await to.write_all(std::as_bytes(std::span(record)));
    co_return record;
}

/// Split-mode ECH client-facing server (RFC 9849 section 3.1, "split mode"). Decrypts the ClientHello on
/// `client` with `keys`, awaits `route(ech_route)` for a connected backend byte stream, sends it the
/// ClientHelloInner (or the original ClientHello when decryption fails), answers a HelloRetryRequest by
/// decrypting the second ClientHello with the same HPKE context, and then relays both directions unchanged.
/// The frontend never terminates TLS. A backend that receives ClientHelloInner must set
/// tls::config::ech_backend, and only for connections from this frontend. Both streams belong to the
/// running context.
template <byte_stream Client, class Route>
task<relay_result> serve_ech_frontend(Client client, ech_keys keys, Route route, relay_options options = {})
{
    auto hello = co_await inspect_client_hello(client);
    ech_frontend frontend(std::move(keys));
    auto inner =
        frontend.open(crypto::bytes(reinterpret_cast<const std::uint8_t*>(hello.message.data()), hello.message.size()));
    ech_route target{
        .server_name = std::string(
            inner ? parse_client_hello(ech_split_access::text(*inner)).server_name : hello.hello().server_name
        ),
        .ech_accepted = inner.has_value()
    };
    auto backend = co_await route(std::as_const(target));
    if (!inner)
    {
        co_await backend.write_all(std::as_bytes(std::span(hello.records)));
        co_return co_await pace::relay(client, backend, options);
    }
    const auto first = ech_split_access::records(*inner);
    co_await backend.write_all(std::as_bytes(std::span(first)));
    // The backend's first handshake message is a ServerHello or a HelloRetryRequest.
    crypto::buffer reply;
    for (;;)
    {
        auto record = co_await forward_tls_record(backend, client);
        if (record[0] != 22)
        {
            throw std::invalid_argument("ECH backend did not answer with a handshake record");
        }
        reply.insert(reply.end(), record.begin() + 5, record.end());
        if (reply.size() >= 4
            && reply.size() >= 4 + ((std::size_t{reply[1]} << 16) | (std::size_t{reply[2]} << 8) | reply[3]))
        {
            break;
        }
    }
    const bool retry =
        reply.size() >= 38 && reply[0] == 2
        && std::equal(ech_split_access::retry_random.begin(), ech_split_access::retry_random.end(), reply.begin() + 6);
    if (retry)
    {
        // A compatibility ChangeCipherSpec may precede the second ClientHello.
        crypto::buffer pending;
        for (;;)
        {
            crypto::buffer header(5);
            co_await pace::read_exact(client, std::as_writable_bytes(std::span(header)));
            if (header[0] != 20)
            {
                pending = std::move(header);
                break;
            }
            crypto::buffer body((std::size_t{header[3]} << 8) | header[4]);
            co_await pace::read_exact(client, std::as_writable_bytes(std::span(body)));
            header.insert(header.end(), body.begin(), body.end());
            co_await backend.write_all(std::as_bytes(std::span(header)));
        }
        auto second = co_await inspect_client_hello(client, std::move(pending));
        auto second_inner = frontend.open(
            crypto::bytes(reinterpret_cast<const std::uint8_t*>(second.message.data()), second.message.size())
        );
        if (!second_inner)
        {
            throw std::invalid_argument("second ClientHello does not continue the accepted ECH handshake");
        }
        const auto records = ech_split_access::records(*second_inner);
        co_await backend.write_all(std::as_bytes(std::span(records)));
    }
    co_return co_await pace::relay(client, backend, options);
}
} // namespace pace::tls
#endif
