#include <pace/dns/encrypted.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/tls/native_stream.hpp>
#include "dns/transport.hpp"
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
using tls_stream = tls::native_stream<tcp::stream>;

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
    co_return co_await pace::read_exact(stream, size);
}

task<tls_stream> handshake(const tcp::endpoint& peer, tls::config config, std::string name)
{
    auto socket = co_await tcp::connect(peer);
    auto stream = tls_stream::client(std::move(socket), std::move(config), std::move(name));
    co_await stream.handshake();
    co_return stream;
}

struct dot_driver
{
    std::string name;
    tls::config config;
    dot_profile profile;

    // Native TLS permits one operation at a time. Each active query borrows a whole connection, and one
    // idle connection per endpoint can be reused. Map entries remain valid for their timers and exchanges.
    struct connection
    {
        std::optional<tls_stream> stream;
        deadline expires;
        io_context::timer_handle idle;
    };

    std::map<std::string, connection> connections;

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
                if (profile == dot_profile::strict || e.description != tls::wire::alert_description::bad_certificate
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
        co_return co_await handshake(peer, std::move(unverified), name.empty() ? peer.address : name);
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
                packet = co_await framed_exchange(stream.value(), question);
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
            if (profile == dot_profile::strict)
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
            packet = co_await framed_exchange(stream.value(), question);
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

std::shared_ptr<const transport> dns_over_tls(std::string server_name, tls::config configuration)
{
    return dns_over_tls(std::move(server_name), std::move(configuration), dot_profile::strict);
}

std::shared_ptr<const transport> dns_over_tls(
    std::string server_name,
    tls::config configuration,
    dot_profile profile,
    std::uint16_t plaintext_port
)
{
    if (profile != dot_profile::strict && profile != dot_profile::opportunistic)
    {
        throw std::invalid_argument("invalid DNS over TLS profile");
    }
    if (server_name.size() > 253 || server_name.ends_with('.') || server_name.find('\0') != std::string::npos
        || (profile == dot_profile::strict && (server_name.empty() || configuration.insecure_skip_verify)))
    {
        throw std::invalid_argument("invalid TLS peer authentication for DNS over TLS");
    }
    if (server_name.empty()
        && (configuration.verify_peer || configuration.certificate_pin || configuration.spki_pin
            || configuration.resume))
    {
        throw std::invalid_argument("DNS over TLS verification requires a peer name");
    }
    if (profile == dot_profile::opportunistic && (plaintext_port == 0 || plaintext_port == 853))
    {
        throw std::invalid_argument("invalid plaintext fallback port for DNS over TLS");
    }
    // DNS queries are sent only after the TLS handshake.
    configuration.max_early_data = 0;
    return std::make_shared<transport>(transport{
        853,
        profile == dot_profile::opportunistic ? std::optional{plaintext_port} : std::nullopt,
        [name = std::move(server_name), config = std::move(configuration), profile]
        { return dot_driver{name, config, profile, {}}; }
    });
}
} // namespace pace::dns
