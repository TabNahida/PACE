#include <pace/p2p.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include "p2p/consent.hpp"

#include <array>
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
} // namespace

struct udp_session::state
{
    udp::socket socket;
    selected_pair pair;
    credentials local, remote;
    std::string tie;
    detail::consent consent;
    udp::endpoint peer{pair.remote.address, pair.remote.port};
    channel<std::vector<std::byte>> inbox{socket.context(), 32};
    session_stats counters{};
    bool started = false, closed = false;

    bool writable() const noexcept
    {
        return !closed && consent.valid(clock_type::now());
    }

    task<void> transmit(std::span<const std::byte> data)
    {
        const udp::send_access::check guard{
            .valid = [](const void* self) { return static_cast<const state*>(self)->writable(); },
            .state = this
        };
        const auto count = co_await udp::send_access::send(socket, data, peer, nullptr, guard);
        if (count == udp::send_access::check::rejected)
        {
            denied();
        }
    }

    task<void> control(const udp::endpoint& sender, std::string_view packet)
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

    task<void> pump()
    {
        std::array<std::byte, 65536> buffer;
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
            const auto wake = consent.wake();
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
            const auto& sender = datagram.sender;
            if (datagram.truncated || sender.address != peer.address || sender.port != peer.port || sender.scope_id)
            {
                continue;
            }
            const auto data = std::span(buffer).first(datagram.size);
            if (stun_frame(as_string_view(data)))
            {
                co_await control(sender, as_string_view(data));
            }
            else if (inbox.try_send(std::vector<std::byte>(data.begin(), data.end())) == send_status::full)
            {
                ++counters.dropped_datagrams;
            }
        }
    }
};

udp_session::udp_session(
    udp::socket socket,
    selected_pair pair,
    credentials local,
    credentials remote,
    std::string tie,
    clock_type::time_point confirmed
)
    : state_(new state{
          std::move(socket),
          std::move(pair),
          std::move(local),
          std::move(remote),
          std::move(tie),
          detail::consent(confirmed)
      })
{
    udp::send_access::share(state_->socket);
}

udp_session::udp_session(udp_session&&) noexcept = default;
udp_session::~udp_session() = default;

const selected_pair& udp_session::pair() const noexcept
{
    return state_->pair;
}

session_stats udp_session::stats() const noexcept
{
    return state_->counters;
}

bool udp_session::matches_generation(const credentials& local, const credentials& remote) const noexcept
{
    return state_ && state_->local.ufrag == local.ufrag && state_->remote.ufrag == remote.ufrag
           && state_->local.password == local.password && state_->remote.password == remote.password;
}

bool udp_session::writable() const noexcept
{
    return state_ && state_->writable();
}

void udp_session::close() noexcept
{
    if (state_ && !state_->closed)
    {
        state_->closed = true;
        state_->inbox.close();
        state_->socket.close();
    }
}

task<void> udp_session::run()
{
    if (std::exchange(state_->started, true))
    {
        throw std::logic_error("UDP session already running");
    }
    try
    {
        co_await state_->pump();
    }
    catch (const std::system_error&)
    {
        if (state_->closed)
        {
            co_return;
        }
        close();
        throw;
    }
    catch (...)
    {
        close();
        throw;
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
    co_await state_->transmit(payload);
}

task<std::optional<std::vector<std::byte>>> udp_session::receive()
{
    co_return co_await state_->inbox.receive();
}
} // namespace pace::p2p
