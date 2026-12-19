#include <pace/runtime/operation.hpp>
#include "webrtc/transport.hpp"

#include <algorithm>
#include <exception>

namespace pace::webrtc
{
namespace
{
using namespace std::chrono_literals;

task<void> flush(udp_session& session, detail::dtls_engine& engine)
{
    for (auto& packet : engine.drain_datagrams())
    {
        co_await session.send(packet);
    }
}

task<void> handshake(udp_session& session, detail::dtls_engine& engine)
{
    const auto parent = co_await this_task::cancellation();
    auto delay = 1s;
    auto retry = deadline::after(delay);
    co_await flush(session, engine);
    while (!engine.ready())
    {
        parent.throw_if_cancelled();
        const auto flight = engine.flight();
        if (retry.expired())
        {
            engine.retransmit();
            delay = std::min(delay * 2, 60s);
            retry = deadline::after(delay);
        }
        else
        {
            std::exception_ptr failure;
            auto alert = tls::wire::alert_description::handshake_failure;
            try
            {
                auto packet = co_await with_deadline(retry, session.receive());
                if (!packet)
                {
                    throw std::system_error(
                        std::make_error_code(std::errc::connection_aborted),
                        "ICE closed during DTLS"
                    );
                }
                engine.ingest(*packet);
            }
            catch (const tls::wire::protocol_error& error)
            {
                failure = std::current_exception();
                alert = error.description;
            }
            catch (const std::system_error& error)
            {
                parent.throw_if_cancelled();
                if (error.code() == std::errc::timed_out && retry.expired())
                {
                    continue;
                }
                throw;
            }
            if (failure)
            {
                auto packet = engine.fail(alert);
                if (!packet.empty())
                {
                    try
                    {
                        co_await session.send(packet);
                    }
                    catch (const std::system_error&)
                    {
                        // Reporting a protocol failure is best effort. Keep the original error.
                    }
                }
                std::rethrow_exception(failure);
            }
        }
        if (engine.flight() != flight)
        {
            delay = 1s;
            retry = deadline::after(delay);
        }
        co_await flush(session, engine);
    }
    if (engine.closed())
    {
        throw std::system_error(std::make_error_code(std::errc::connection_aborted), "DTLS closed");
    }
}
} // namespace

task<dtls_session> open_dtls(
    udp_session& session,
    std::shared_ptr<const crypto::credentials> identity,
    data_description local,
    data_description peer,
    std::chrono::milliseconds timeout
)
{
    if (timeout.count() <= 0 || timeout > std::chrono::seconds(60))
    {
        throw std::invalid_argument("invalid DTLS handshake timeout");
    }
    if (!session.matches_generation(local.ice, peer.ice))
    {
        throw std::invalid_argument("DTLS descriptions belong to another ICE generation");
    }
    auto engine = std::make_unique<detail::dtls_engine>(std::move(identity), local, peer);
    co_await with_deadline(deadline::after(timeout), handshake(session, *engine));
    co_return dtls_session(session, std::move(engine));
}

dtls_session::dtls_session(udp_session& session, std::unique_ptr<detail::dtls_engine> engine)
    : transport_(&session)
    , engine_(std::move(engine))
{
}

dtls_session::dtls_session(dtls_session&&) noexcept = default;
dtls_session::~dtls_session() = default;

bool dtls_session::active() const noexcept
{
    return engine_->active();
}

const crypto::certificate_chain& dtls_session::peer_certificates() const noexcept
{
    return engine_->certificates();
}

task<void> dtls_session::send(std::span<const std::byte> payload)
{
    auto packet = engine_->write(payload);
    co_await transport_->send(packet);
}

task<std::optional<std::vector<std::byte>>> dtls_session::receive()
{
    for (;;)
    {
        if (auto data = engine_->read())
        {
            co_return data;
        }
        if (engine_->closed())
        {
            co_return std::nullopt;
        }
        auto packet = co_await transport_->receive();
        if (!packet)
        {
            co_return std::nullopt;
        }
        engine_->ingest(*packet);
        co_await flush(*transport_, *engine_);
    }
}

task<void> dtls_session::close()
{
    auto alert = engine_->shutdown();
    if (!alert.empty())
    {
        co_await transport_->send(alert);
    }
}
} // namespace pace::webrtc
