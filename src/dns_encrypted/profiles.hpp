#pragma once
#include <pace/dns/encrypted.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include "tls/wire.hpp"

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
                catch (const tls::wire::protocol_error& error)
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
