#include <pace/p2p.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include "p2p/consent.hpp"
#include "p2p/turn.hpp"

#include <array>
#include <exception>
#include <system_error>
#include <utility>

namespace pace::p2p
{
namespace
{
using clock_type = deadline::clock;

bool stun_frame(std::string_view packet)
{
    return packet.size() >= 8 && (static_cast<unsigned char>(packet[0]) & 0xc0) == 0
           && packet.substr(4, 4) == "\x21\x12\xa4\x42";
}

[[noreturn]] void denied()
{
    throw std::system_error(std::make_error_code(std::errc::permission_denied), "UDP consent lost");
}

struct transport
{
    udp::socket socket;
    selected_pair pair;
    credentials local, remote;
    std::string tie;
    detail::consent consent;
    std::shared_ptr<detail::turn_path> via;
    udp::endpoint peer{pair.remote.address, pair.remote.port};
    bool closed = false;

    task<void> retire()
    {
        closed = true;
        if (via)
        {
            try
            {
                co_await via->release(socket);
            }
            catch (...)
            {
                socket.close();
                throw;
            }
        }
        socket.close();
    }

    bool writable() const noexcept
    {
        return !closed && (!via || via->valid()) && consent.valid(clock_type::now());
    }

    task<void> transmit(std::span<const std::byte> data)
    {
        const udp::send_access::check guard{
            .valid = [](const void* self) { return static_cast<const transport*>(self)->writable(); },
            .state = this
        };
        std::string packet;
        if (via)
        {
            packet = via->wrap(peer, as_string_view(data));
            data = as_bytes(packet);
        }
        const auto count = co_await udp::send_access::send(socket, data, via ? via->server : peer, nullptr, guard);
        if (count == udp::send_access::check::rejected)
        {
            denied();
        }
    }

    task<void> control(session_stats& counters, const udp::endpoint& sender, std::string_view packet)
    {
        if (packet.starts_with(std::string_view("\0\1", 2)))
        {
            const auto answer = reply_to_check(pair, local, remote, sender, packet);
            if (answer)
            {
                co_await transmit(as_bytes(*answer));
            }
            co_return;
        }
        const auto msg = detail::authenticate(packet, remote.password);
        if (!msg || msg->conflict)
        {
            co_return;
        }
        if (!msg->forbidden)
        {
            const auto mapping = detail::peer_mapping(msg->mapped, msg->transaction);
            if (!mapping || mapping->family != sender.family)
            {
                co_return;
            }
        }
        if (consent.confirm(msg->transaction, clock_type::now(), msg->forbidden))
        {
            if (msg->forbidden)
            {
                denied();
            }
            ++counters.consent_responses;
        }
    }

    task<void> pump(channel<std::vector<std::byte>>& inbox, session_stats& counters)
    {
        std::array<std::byte, 65536> buffer{};
        const auto parent = co_await this_task::cancellation();
        while (!closed)
        {
            const auto now = clock_type::now();
            if (!consent.valid(now))
            {
                denied();
            }
            const auto id = consent.issue(now);
            if (!id.empty())
            {
                const auto packet = detail::probe(id, local, remote, pair.role, tie, false);
                co_await transmit(as_bytes(packet));
                ++counters.consent_requests;
                continue;
            }
            auto wake = consent.wake();
            if (via)
            {
                wake = earlier(wake, co_await via->maintain(socket));
            }
            udp::datagram datagram;
            try
            {
                datagram = co_await with_deadline(wake, socket.receive_from(buffer));
            }
            catch (const std::system_error& e)
            {
                parent.throw_if_cancelled();
                if (e.code() == std::errc::timed_out && wake.expired())
                {
                    continue;
                }
                throw;
            }
            if (closed || datagram.truncated)
            {
                continue;
            }
            auto& sender = datagram.sender;
            auto packet = as_string_view(std::span(buffer).first(datagram.size));
            if (via && !via->unwrap(sender, packet))
            {
                continue;
            }
            if (sender.address != peer.address || sender.port != peer.port || sender.scope_id)
            {
                continue;
            }
            const auto data = as_bytes(packet);
            if (stun_frame(as_string_view(data)))
            {
                co_await control(counters, sender, as_string_view(data));
            }
            else if (inbox.try_send(std::vector<std::byte>(data.begin(), data.end())) == send_status::full)
            {
                ++counters.dropped_datagrams;
            }
        }
    }
};

} // namespace

struct udp_session::state
{
    std::shared_ptr<transport> active;
    channel<std::vector<std::byte>> inbox{active->socket.context(), 32};
    session_stats counters{};
    bool started = false, closed = false;
};

udp_session::udp_session(
    udp::socket socket,
    selected_pair pair,
    credentials local,
    credentials remote,
    std::string tie,
    clock_type::time_point confirmed,
    std::shared_ptr<detail::turn_path> via
)
    : state_(new state{std::make_shared<transport>(transport{
          std::move(socket),
          std::move(pair),
          std::move(local),
          std::move(remote),
          std::move(tie),
          detail::consent(confirmed),
          std::move(via)
      })})
{
    udp::send_access::share(state_->active->socket);
}

udp_session::udp_session(udp_session&&) noexcept = default;
udp_session::~udp_session() = default;

const selected_pair& udp_session::pair() const noexcept
{
    return state_->active->pair;
}

session_stats udp_session::stats() const noexcept
{
    return state_->counters;
}

bool udp_session::matches_generation(const credentials& local, const credentials& remote) const noexcept
{
    return state_ && state_->active->local.ufrag == local.ufrag && state_->active->remote.ufrag == remote.ufrag
           && state_->active->local.password == local.password && state_->active->remote.password == remote.password;
}

bool udp_session::writable() const noexcept
{
    return state_ && state_->active->writable();
}

task<void> udp_session::restart(udp_session next)
{
    const bool ready = state_ && !state_->closed && next.writable() && !next.state_->started;
    if (ready)
    {
        auto old = state_->active;
        const auto& fresh = *next.state_->active;
        if (&old->socket.context() == &fresh.socket.context() && old->pair.role == fresh.pair.role
            && old->local.ufrag != fresh.local.ufrag && old->remote.ufrag != fresh.remote.ufrag
            && old->local.password != fresh.local.password && old->remote.password != fresh.remote.password)
        {
            state_->active = std::move(next.state_->active);
            co_await shield(old->retire());
            co_return;
        }
    }
    // The caller has transferred ownership and cannot release the rejected
    // allocation. Clean up a fresh replacement on its owning context only.
    if (next.state_ && !next.state_->closed && !next.state_->started
        && &next.state_->active->socket.context() == &this_context())
    {
        co_await shield(next.shutdown());
    }
    if (!ready)
    {
        throw std::logic_error("restart requires a fresh nominated session");
    }
    throw std::invalid_argument("incompatible ICE restart");
}

task<void> udp_session::shutdown()
{
    if (state_ && !state_->closed)
    {
        state_->closed = true;
        state_->inbox.close();
        co_await state_->active->retire();
    }
}

void udp_session::close() noexcept
{
    if (state_ && !state_->closed)
    {
        state_->closed = true;
        state_->inbox.close();
        state_->active->closed = true;
        state_->active->socket.close();
    }
}

task<void> udp_session::run()
{
    if (std::exchange(state_->started, true))
    {
        throw std::logic_error("UDP session already running");
    }
    const auto parent = co_await this_task::cancellation();
    std::exception_ptr failure;
    try
    {
        while (!state_->closed)
        {
            auto active = state_->active;
            try
            {
                co_await active->pump(state_->inbox, state_->counters);
            }
            catch (const std::system_error&)
            {
                if (active == state_->active)
                {
                    throw;
                }
                parent.throw_if_cancelled();
            }
        }
    }
    catch (const std::system_error&)
    {
        if (state_->closed)
        {
            co_return;
        }
        failure = std::current_exception();
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure)
    {
        // Use the allocation's bounded deletion attempt even if the pump
        // lost consent or its parent cancelled. Preserve the original error.
        co_await shield(shutdown());
        std::rethrow_exception(failure);
    }
    close();
}

task<void> udp_session::send(std::span<const std::byte> payload)
{
    if (!writable())
    {
        denied();
    }
    if (stun_frame(as_string_view(payload)))
    {
        throw std::invalid_argument("reserved STUN datagram");
    }
    auto active = state_->active;
    co_await active->transmit(payload);
}

task<std::optional<std::vector<std::byte>>> udp_session::receive()
{
    co_return co_await state_->inbox.receive();
}
} // namespace pace::p2p
