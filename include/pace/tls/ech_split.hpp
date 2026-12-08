#pragma once

#ifdef PACE_HAS_TLS
#include <pace/net/relay.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/stream.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace pace::tls
{
/// Where a split-mode ECH frontend sends a connection.
struct ech_route
{
    /// The ClientHelloInner's server name after a successful decryption, otherwise the outer one: the public
    /// name for a client whose ECH configuration is stale, or the real name for a client without ECH.
    std::string server_name{};
    /// True when the frontend decrypted the ClientHello and forwards ClientHelloInner. A backend for a false
    /// route sees the original ClientHello; serving the public name there lets the client receive retry_configs.
    bool ech_accepted = false;
};

/// Implementation support for serve_ech_frontend; not part of the API.
struct ech_split_access
{
    template <byte_stream Client, class Route>
    static task<relay_result> serve(
        Client client,
        ech_keys keys,
        Route route,
        relay_options options,
        std::vector<std::byte> pre_read,
        deadline handshake_deadline
    );

    // RFC 8446 section 4.1.3: the ServerHello.random of a HelloRetryRequest.
    static constexpr std::array<std::byte, 32> retry_random{
        std::byte{0xcf}, std::byte{0x21}, std::byte{0xad}, std::byte{0x74}, std::byte{0xe5}, std::byte{0x9a},
        std::byte{0x61}, std::byte{0x11}, std::byte{0xbe}, std::byte{0x1d}, std::byte{0x8c}, std::byte{0x02},
        std::byte{0x1e}, std::byte{0x65}, std::byte{0xb8}, std::byte{0x91}, std::byte{0xc2}, std::byte{0xa2},
        std::byte{0x11}, std::byte{0x16}, std::byte{0x7a}, std::byte{0xbb}, std::byte{0x8c}, std::byte{0x5e},
        std::byte{0x07}, std::byte{0x9e}, std::byte{0x09}, std::byte{0xe2}, std::byte{0xc8}, std::byte{0xa8},
        std::byte{0x33}, std::byte{0x9c}
    };

    // A handshake message as plaintext handshake records of at most 2^14 bytes.
    static std::vector<std::byte> records(std::span<const std::byte> message)
    {
        std::vector<std::byte> out;
        while (!message.empty())
        {
            const auto size = std::min<std::size_t>(message.size(), 16384);
            out.insert(
                out.end(),
                {std::byte{22},
                 std::byte{3},
                 std::byte{3},
                 static_cast<std::byte>(size >> 8),
                 static_cast<std::byte>(size & 0xff)}
            );
            out.insert(out.end(), message.begin(), message.begin() + static_cast<std::ptrdiff_t>(size));
            message = message.subspan(size);
        }
        return out;
    }

    static std::size_t octet(std::byte value) noexcept
    {
        return std::to_integer<std::size_t>(value);
    }

    [[noreturn]] static void invalid(const char* reason)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), reason);
    }

    // Reads one plaintext record from `from`, writes it unchanged to `to` and returns it.
    template <byte_stream From, byte_stream To>
    static task<std::vector<std::byte>> forward_record(From& from, To& to)
    {
        std::vector<std::byte> record(5);
        co_await pace::read_exact(from, std::as_writable_bytes(std::span(record)));
        const auto size = (octet(record[3]) << 8) | octet(record[4]);
        if (record[1] != std::byte{3} || size == 0 || size > 16384 + 256)
        {
            invalid("invalid TLS record from the ECH backend");
        }
        record.resize(5 + size);
        co_await pace::read_exact(from, std::as_writable_bytes(std::span(record).subspan(5)));
        co_await to.write_all(std::as_bytes(std::span(record)));
        co_return record;
    }
};

template <byte_stream Client, class Route>
task<relay_result> ech_split_access::serve(
    Client client,
    ech_keys keys,
    Route route,
    relay_options options,
    std::vector<std::byte> pre_read,
    deadline handshake_deadline
)
{
    auto inspection = detail::inspect_client_hello_owned(client, std::move(pre_read));
    auto hello = co_await with_deadline(handshake_deadline, std::move(inspection));
    ech_frontend frontend(std::move(keys));
    auto inner = frontend.open(hello.message);
    ech_route target{
        .server_name = std::string(inner ? parse_client_hello(*inner).server_name : hello.hello().server_name),
        .ech_accepted = inner.has_value()
    };
    auto backend = co_await with_deadline(handshake_deadline, route(std::as_const(target)));
    if (!inner)
    {
        co_await with_deadline(handshake_deadline, backend.write_all(std::as_bytes(std::span(hello.records))));
        std::array<std::byte, 4096> answer{};
        const auto count = co_await with_deadline(handshake_deadline, backend.read_some(answer));
        if (!count)
        {
            invalid("ECH backend closed before answering the ClientHello");
        }
        co_await with_deadline(handshake_deadline, client.write_all(std::span(answer).first(count)));
        auto result = co_await pace::relay(client, backend, options);
        result.b_to_a += count;
        co_return result;
    }
    const auto first = ech_split_access::records(*inner);
    co_await with_deadline(handshake_deadline, backend.write_all(std::as_bytes(std::span(first))));
    // The backend's first handshake message is a ServerHello or a HelloRetryRequest.
    std::vector<std::byte> reply;
    for (;;)
    {
        auto record = co_await with_deadline(handshake_deadline, forward_record(backend, client));
        if (record[0] != std::byte{22})
        {
            invalid("ECH backend did not answer with a handshake record");
        }
        reply.insert(reply.end(), record.begin() + 5, record.end());
        if (reply.size() < 4)
        {
            continue;
        }
        const auto size = 4
                          + ((ech_split_access::octet(reply[1]) << 16) | (ech_split_access::octet(reply[2]) << 8)
                             | ech_split_access::octet(reply[3]));
        if (reply[0] != std::byte{2} || size > 131072 || reply.size() > size)
        {
            invalid("invalid ServerHello from the ECH backend");
        }
        if (reply.size() == size)
        {
            break;
        }
    }
    const bool retry =
        reply.size() >= 38 && reply[0] == std::byte{2}
        && std::equal(ech_split_access::retry_random.begin(), ech_split_access::retry_random.end(), reply.begin() + 6);
    if (retry)
    {
        // Skip rejected early data up to a fixed ciphertext budget (RFC 8446 section 4.2.10).
        // A single compatibility ChangeCipherSpec can also precede the second ClientHello.
        std::size_t budget = std::size_t{1024} * 1024;
        bool changed_cipher = false;
        std::vector<std::byte> pending(5);
        for (;;)
        {
            co_await with_deadline(
                handshake_deadline,
                pace::read_exact(client, std::as_writable_bytes(std::span(pending)))
            );
            if (pending[0] == std::byte{22})
            {
                break;
            }
            const auto size = (ech_split_access::octet(pending[3]) << 8) | ech_split_access::octet(pending[4]);
            const bool change = pending[0] == std::byte{20} && size == 1 && !changed_cipher;
            const bool early = pending[0] == std::byte{23} && size > 0 && size <= 16384 + 256;
            if (pending[1] != std::byte{3} || pending[2] != std::byte{3} || (!change && !early) || size + 5 > budget)
            {
                invalid("invalid record before the second ECH ClientHello");
            }
            pending.resize(5 + size);
            co_await with_deadline(
                handshake_deadline,
                pace::read_exact(client, std::as_writable_bytes(std::span(pending)).subspan(5))
            );
            if (change)
            {
                if (pending.back() != std::byte{1})
                {
                    invalid("invalid ChangeCipherSpec in an ECH retry");
                }
                co_await with_deadline(handshake_deadline, backend.write_all(std::as_bytes(std::span(pending))));
                changed_cipher = true;
            }
            budget -= pending.size();
            pending.resize(5);
        }
        auto inspection = detail::inspect_client_hello_owned(client, std::move(pending));
        auto second = co_await with_deadline(handshake_deadline, std::move(inspection));
        auto second_inner = frontend.open(second.message);
        if (!second_inner)
        {
            invalid("second ClientHello does not continue the accepted ECH handshake");
        }
        const auto records = ech_split_access::records(*second_inner);
        co_await with_deadline(handshake_deadline, backend.write_all(std::as_bytes(std::span(records))));
    }
    co_return co_await pace::relay(client, backend, options);
}

/// Split-mode ECH client-facing server (RFC 9849 section 3.1, "split mode"). Decrypts the ClientHello on
/// `client` with `keys`, awaits `route(ech_route)` for a connected backend byte stream, sends it the
/// ClientHelloInner (or the original ClientHello when decryption fails), answers a HelloRetryRequest by
/// decrypting the second ClientHello with the same HPKE context, and then relays both directions unchanged.
/// The frontend never terminates TLS. A backend that receives ClientHelloInner must set
/// tls::config::ech_backend for connections from this frontend only. Both streams belong to the running context.
/// `route` is called once with a const ech_route& and must return a task (or other awaitable) yielding a connected
/// byte stream. The ClientHello exchange, including the route call, is bounded by `hello_timeout`, 5 seconds by
/// default, as a server policy against slow clients; the enclosing boundary's deadline and cancellation apply too.
/// A malformed ClientHello or backend reply throws std::system_error(protocol_error), and a `hello_timeout` that is
/// not positive throws std::invalid_argument.
template <byte_stream Client, class Route>
task<relay_result> serve_ech_frontend(
    Client client,
    ech_keys keys,
    Route route,
    relay_options options = {},
    std::chrono::milliseconds hello_timeout = std::chrono::seconds(5)
)
{
    constexpr bool route_takes_ech_route = std::invocable<Route&, const ech_route&>;
    static_assert(
        route_takes_ech_route,
        "tls::serve_ech_frontend: the route must be callable with a const ech_route& and return a task (or other "
        "awaitable) yielding a connected byte stream"
    );
    if constexpr (!route_takes_ech_route)
    {
        throw std::logic_error("invalid ECH route"); // Reported by the static_assert above.
    }
    else
    {
        if (hello_timeout.count() <= 0)
        {
            throw std::invalid_argument("ECH frontend hello timeout must be positive");
        }
        return ech_split_access::serve(
            std::move(client),
            std::move(keys),
            std::move(route),
            std::move(options),
            {},
            deadline::after(hello_timeout)
        );
    }
}
} // namespace pace::tls
#endif
