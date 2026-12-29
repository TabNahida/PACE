#pragma once
#include <pace/dns/encrypted.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/this_context.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/stream.hpp>
#include "dns/custom.hpp"
#include "tls/wire.hpp"

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace pace::dns
{
struct connection_gate
{
    explicit connection_gate(channel<int>& slot)
        : slot_(&slot)
    {
    }

    connection_gate(const connection_gate&) = delete;
    connection_gate& operator=(const connection_gate&) = delete;

    void release()
    {
        if (auto* slot = std::exchange(slot_, nullptr))
        {
            (void)slot->try_send(1);
        }
    }

    ~connection_gate()
    {
        release();
    }

private:
    channel<int>* slot_;
};

inline std::optional<std::uint16_t> fallback_port(
    privacy_profile profile,
    const tls::config& config,
    std::uint16_t fallback,
    std::uint16_t secure
)
{
    if (profile == privacy_profile::strict)
    {
        if (config.insecure_skip_verify)
        {
            throw std::invalid_argument("strict encrypted DNS requires peer verification");
        }
        return {};
    }
    if (profile != privacy_profile::opportunistic || fallback == 0 || fallback == secure)
    {
        throw std::invalid_argument("invalid encrypted DNS fallback configuration");
    }
    return fallback;
}

inline tls::config without_authentication(tls::config settings)
{
    settings.insecure_skip_verify = true;
    settings.request_ocsp = false;
    settings.verify_peer = {};
    settings.certificate_pin.reset();
    settings.spki_pin.reset();
    settings.identity.reset();
    settings.select_client_identity = {};
    settings.resume.reset();
    settings.on_ticket = {};
    settings.max_early_data = 0;
    return settings;
}

/// The application's route from encrypted DNS options, or null when PACE's sockets are used.
inline std::shared_ptr<const custom_transport> custom_route(custom_transport& via)
{
    if (!via.open_datagram && !via.open_stream)
    {
        return nullptr;
    }
    auto route = std::make_shared<const custom_transport>(std::move(via));
    via = {};
    return route;
}

/// A TLS client over a stream from via.open_stream, as tls::connect does over TCP, including one ECH retry. The
/// handshake ends when the calling task is cancelled or expires, even if the stream does not observe that.
/// `full_duplex` requires a stream that allows one read and one write at once; another one is a configuration error
/// (std::invalid_argument), which no plaintext fallback hides.
inline task<tls::stream> connect_custom_tls(
    const custom_transport& via,
    const tcp::endpoint& peer,
    tls::config settings,
    std::string name,
    bool full_duplex = false
)
{
    const auto token = co_await this_task::cancellation();
    for (unsigned attempt = 0;; ++attempt)
    {
        auto transport = co_await via.open_stream(peer);
        if (full_duplex && !transport.supports_concurrent_io())
        {
            transport.close();
            throw std::invalid_argument(
                "DNS over HTTPS needs a stream from open_stream that allows one read and one write at once"
            );
        }
        std::optional<tls::stream> secure;
        secure.emplace(std::move(transport), settings, tls::role::client);
        try
        {
            const close_on_cancel guard(this_context(), token, [&secure] { secure->close(); });
            co_await secure->handshake(name);
            co_return std::move(*secure);
        }
        catch (const tls::ech_retry_error& retry)
        {
            if (attempt || retry.retry_configs().empty())
            {
                throw;
            }
            settings.ech_configs = retry.retry_configs();
            settings.resume.reset();
            settings.max_early_data = 0;
        }
        catch (const std::system_error&)
        {
            token.throw_if_cancelled();
            throw;
        }
    }
}

// Only local verification failures qualify. A peer can send bad_certificate for a different reason.
inline bool local_certificate_failure(const tls::alert_error& error) noexcept
{
    return !error.from_peer() && error.description() == tls::alert::bad_certificate;
}

template <class T, class Retry>
task<std::optional<T>> establish(task<T> dial, Retry retry, bool verified, deadline fallback_deadline)
{
    if (fallback_deadline.time() == deadline::clock::time_point::max())
    {
        co_return co_await std::move(dial);
    }
    const auto parent = co_await this_task::cancellation();
    try
    {
        co_return co_await with_deadline(
            fallback_deadline,
            [&]() -> task<T>
            {
                try
                {
                    co_return co_await std::move(dial);
                }
                catch (const tls::alert_error& error)
                {
                    if (!verified || !local_certificate_failure(error))
                    {
                        throw;
                    }
                }
                catch (const tls::wire::protocol_error& error) // QUIC handshake
                {
                    if (!verified || error.description != tls::wire::alert_description::bad_certificate)
                    {
                        throw;
                    }
                }
                co_return co_await retry();
            }
        );
    }
    catch (const std::system_error& error)
    {
        if (error.code() == std::errc::operation_canceled)
        {
            throw;
        }
        parent.throw_if_cancelled();
        co_return std::nullopt;
    }
}
} // namespace pace::dns
