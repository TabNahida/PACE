#include <pace/dns/encrypted.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/tls/stream.hpp>
#include "dns/custom.hpp"
#include "dns/transport.hpp"
#include "dns_encrypted/profiles.hpp"
#include "tls/wire.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace pace::dns
{
namespace
{
using tls_stream = tls::stream;

task<std::string> framed_exchange(tls_stream& stream, const std::string& question)
{
    std::string frame;
    wire::append16(frame, static_cast<std::uint16_t>(question.size()));
    frame += question;
    co_await stream.write_all(as_bytes(frame));
    auto header = co_await pace::read_exact(stream, 2);
    auto size = static_cast<unsigned char>(header[0]) * 256u + static_cast<unsigned char>(header[1]);
    if (size < 12)
    {
        wire::malformed();
    }
    co_return std::string(as_string_view(co_await pace::read_exact(stream, size)));
}

struct dot_driver
{
    std::string name;
    tls::config config;
    privacy_profile profile;
    std::shared_ptr<const custom_transport> via;

    // Each active query borrows a whole connection, and one
    // idle connection per endpoint can be reused. Map entries remain valid for their timers and exchanges.
    struct connection
    {
        std::optional<tls_stream> stream;
        deadline expires;
        io_context::timer_handle idle;
    };

    std::map<std::string, connection> connections;

    task<tls_stream> handshake(const tcp::endpoint& peer, const tls::config& settings, std::string peer_name) const
    {
        if (via)
        {
            return connect_custom_tls(*via, peer, settings, std::move(peer_name));
        }
        return tls::connect(this_context(), settings, peer, std::move(peer_name));
    }

    // An application stream need not observe cancellation: close it when the query is cancelled or expires.
    task<std::string> exchange(tls_stream& stream, const std::string& question) const
    {
        if (!via)
        {
            co_return co_await framed_exchange(stream, question);
        }
        const auto token = co_await this_task::cancellation();
        try
        {
            const close_on_cancel guard(this_context(), token, [&stream] { stream.close(); });
            co_return co_await framed_exchange(stream, question);
        }
        catch (const std::system_error&)
        {
            token.throw_if_cancelled();
            throw;
        }
    }

    task<tls_stream> connect(const tcp::endpoint& peer)
    {
        if (!name.empty())
        {
            try
            {
                co_return co_await handshake(peer, config, name);
            }
            catch (const tls::wire::protocol_error& e)
            {
                if (profile == privacy_profile::strict || e.description != tls::wire::alert_description::bad_certificate
                    || config.insecure_skip_verify)
                {
                    throw;
                }
            }
        }
        auto unverified = config;
        unverified.insecure_skip_verify = true;
        unverified.verify_peer = {};
        unverified.certificate_pin.reset();
        unverified.spki_pin.reset();
        unverified.resume.reset();
        unverified.on_ticket = {};
        co_return co_await handshake(peer, unverified, name.empty() ? peer.address : name);
    }

    task<std::optional<wire::message>> operator()(
        const tcp::endpoint& peer,
        const wire::question& q,
        bool strict_case,
        std::chrono::milliseconds idle_timeout,
        deadline connect_deadline
    )
    {
        auto& slot = connections[endpoint_key(peer)];
        slot.idle.cancel();
        if (slot.expires.expired())
        {
            slot.stream.reset();
        }
        auto stream = std::exchange(slot.stream, std::nullopt);
        const auto question = wire::dot_packet(q);
        std::string packet;
        if (stream)
        {
            try
            {
                packet = co_await exchange(stream.value(), question);
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::timed_out || e.code() == std::errc::operation_canceled
                    || e.code().category() == error_category())
                {
                    throw;
                }
                // The peer can close an idle connection between queries.
                stream.reset();
            }
        }
        if (!stream)
        {
            if (profile == privacy_profile::strict)
            {
                stream.emplace(co_await connect(peer));
            }
            else
            {
                const auto parent = co_await this_task::cancellation();
                try
                {
                    stream.emplace(co_await with_deadline(connect_deadline, connect(peer)));
                }
                catch (const std::system_error& e)
                {
                    if (e.code() == std::errc::operation_canceled)
                    {
                        throw;
                    }
                    parent.throw_if_cancelled();
                    co_return std::nullopt;
                }
            }
            packet = co_await exchange(stream.value(), question);
        }
        auto msg = wire::decode_reply(packet, q, strict_case, false);
        if (!msg || (msg->flags & 0x0200))
        {
            wire::malformed();
        }
        if (msg->extension && msg->extension->keepalive)
        {
            // Start closing just before the server's advertised timeout. Zero forbids reuse.
            const auto peer_timeout = std::chrono::milliseconds(msg->extension->keepalive.value() * 100);
            idle_timeout = std::min(idle_timeout, peer_timeout - std::chrono::milliseconds(1));
        }
        if (idle_timeout.count() > 0 && !slot.stream)
        {
            slot.expires = deadline::after(idle_timeout);
            slot.idle = stream.value().context().call_at(slot.expires.time(), [&slot] { slot.stream.reset(); });
            slot.stream.emplace(std::move(stream.value()));
        }
        co_return msg;
    }
};
} // namespace

std::shared_ptr<const transport> dns_over_tls(std::string server_name, tls::config configuration, dot_options options)
{
    if ((options.via.open_datagram || options.via.open_stream) && !options.via.open_stream)
    {
        throw std::invalid_argument("DNS over TLS through a custom transport needs open_stream");
    }
    auto via = custom_route(options.via);
    const auto profile = options.profile;
    const auto plaintext_port = options.plaintext_port;
    if (profile != privacy_profile::strict && profile != privacy_profile::opportunistic)
    {
        throw std::invalid_argument("invalid DNS over TLS profile");
    }
    if (server_name.size() > 253 || server_name.ends_with('.') || server_name.find('\0') != std::string::npos
        || (profile == privacy_profile::strict && (server_name.empty() || configuration.insecure_skip_verify)))
    {
        throw std::invalid_argument("invalid TLS peer authentication for DNS over TLS");
    }
    if (server_name.empty()
        && (configuration.verify_peer || configuration.certificate_pin || configuration.spki_pin
            || configuration.resume))
    {
        throw std::invalid_argument("DNS over TLS verification requires a peer name");
    }
    if (profile == privacy_profile::opportunistic && (plaintext_port == 0 || plaintext_port == 853))
    {
        throw std::invalid_argument("invalid plaintext fallback port for DNS over TLS");
    }
    // DNS queries are sent only after the TLS handshake.
    configuration.max_early_data = 0;
    return std::make_shared<transport>(transport{
        853,
        profile == privacy_profile::opportunistic ? std::optional{plaintext_port} : std::nullopt,
        [name = std::move(server_name), config = std::move(configuration), profile, via]
        { return dot_driver{name, config, profile, via, {}}; },
        {},
        via
    });
}
} // namespace pace::dns
