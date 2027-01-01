#include "crypto/packet_cipher.hpp"
#include "net/socket_address.hpp"
#include "quic/core/state.hpp"
#include "runtime/idle_cache.hpp"
#include "tls/configuration.hpp"
#include "tls/ticket_state.hpp"
#include "tls/wire.hpp"

#include <cstring>
#include <limits>

namespace pace::quic::detail
{
namespace
{
struct send_blocks final : pace::detail::idle_cache
{
    struct slot
    {
        std::shared_ptr<send_slab> slab;
        bool recent{};
    };

    static constexpr std::size_t regular = 4;
    static constexpr std::size_t burst = 8;
    std::array<slot, regular + burst> slots;
    std::size_t cursor{};
    using idle_cache::watch;

    send_blocks()
        : idle_cache(trim)
    {
    }

    static bool trim(idle_cache& entry) noexcept
    {
        bool retained = false;
        for (auto& block : static_cast<send_blocks&>(entry).slots)
        {
            if (block.slab)
            {
                // Queued or suspended sends still pin this slot and count
                // towards the socket and worker limits, even while idle.
                if (block.slab.use_count() > 1)
                {
                    block.recent = true;
                }
                else if (!std::exchange(block.recent, false))
                {
                    block.slab.reset();
                    continue;
                }
                retained = true;
            }
        }
        return retained;
    }
};

buffer address_token(const udp::endpoint& peer, std::uint32_t version)
{
    auto out = crypto::detail::copy(crypto::detail::text(peer.address));
    out.push_back(std::byte{0});
    wire::integer(out, 4, peer.scope_id);
    wire::integer(out, 2, peer.port);
    wire::integer(out, 4, version);
    return out;
}

// The group a client's handshake counts against in endpoint::admit: its IPv4 address, or the /64 prefix of an IPv6
// address, the block one subscriber is usually assigned. An IPv4-mapped address keeps its whole IPv4 address.
std::string handshake_source_of(const udp::endpoint& peer)
{
    try
    {
        const auto address = net::parse_socket_address(peer.address, 0, peer.family);
        if (address.family() != address_family::ipv6)
        {
            return peer.address;
        }
        sockaddr_in6 v6{};
        std::memcpy(&v6, &address.storage, sizeof(v6));
        std::array<char, 16> raw{};
        std::memcpy(raw.data(), &v6.sin6_addr, raw.size());
        constexpr std::array<char, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\xff', '\xff'};
        if (std::equal(mapped.begin(), mapped.end(), raw.begin()))
        {
            return peer.address;
        }
        return "/64:" + std::string(raw.data(), 8);
    }
    catch (const std::invalid_argument&)
    {
        return peer.address;
    }
}
} // namespace

configuration::configuration(tls::config cfg, role value, const transport_options& options)
    : settings(std::move(cfg))
    , mode(value)
    , initial_version(
          static_cast<std::uint32_t>(
              options.initial_version.value_or(options.versions.empty() ? version::v1 : options.versions.front())
          )
      )
    , datagram_limit(options.max_datagram_frame_size)
    , assumed_peer_datagram_limit(options.assume_peer_max_datagram_frame_size)
    , max_queued_datagrams(options.max_queued_datagrams)
    , max_queued_datagram_bytes(options.max_queued_datagram_bytes)
    , receive_overflow(options.receive_overflow)
    , initial_bidi_streams(options.initial_max_streams_bidi)
    , initial_uni_streams(options.initial_max_streams_uni)
    , connection_window(options.initial_max_data)
    , stream_window(options.initial_max_stream_data)
    , max_connection_window(options.max_data_window)
    , max_stream_window(options.max_stream_data_window)
    , min_ack_delay(options.min_ack_delay)
    , request_ack_frequency(options.request_ack_frequency)
    , initial_max_path_id(options.initial_max_path_id)
    , retry(options.require_retry)
    , disable_migration(!options.active_migration)
    , log_destination(options.qlog)
    , idle_timeout(options.idle_timeout.value_or(std::chrono::milliseconds::zero()))
    , keep_alive(options.keep_alive)
    , handshake_timeout(options.handshake_timeout)
    , tokens(options.tokens ? options.tokens->store_ : nullptr)
{
    for (auto v : options.versions)
    {
        versions.push_back(static_cast<std::uint32_t>(v));
    }
    if (versions.empty() || versions.size() > 2 || std::ranges::find(versions, initial_version) == versions.end()
        || std::ranges::any_of(versions, [](auto v) { return v != wire::v1 && v != wire::v2; })
        || (versions.size() == 2 && versions.front() == versions.back()))
    {
        throw std::invalid_argument("invalid QUIC version list");
    }
    if (datagram_limit > 65527 || assumed_peer_datagram_limit > 65527)
    {
        throw std::invalid_argument("QUIC DATAGRAM limit exceeds the QUIC UDP payload limit");
    }
    if (!max_queued_datagrams || max_queued_datagrams > 65535 || !max_queued_datagram_bytes
        || (receive_overflow != datagram_overflow::drop_newest && receive_overflow != datagram_overflow::drop_oldest))
    {
        throw std::invalid_argument("invalid QUIC DATAGRAM queue options");
    }
    if (options.idle_timeout
        && (options.idle_timeout->count() <= 0 || *options.idle_timeout > std::chrono::hours(24 * 365)))
    {
        throw std::invalid_argument("invalid QUIC idle timeout");
    }
    if (options.keep_alive && (options.keep_alive->count() <= 0 || *options.keep_alive > std::chrono::hours(24 * 365)))
    {
        throw std::invalid_argument("invalid QUIC keep-alive period");
    }
    if (options.handshake_timeout && options.handshake_timeout->count() <= 0)
    {
        throw std::invalid_argument("invalid QUIC handshake timeout");
    }
    // A window below one packet's payload could never carry a full STREAM frame.
    if (options.initial_max_data < base_mtu || options.initial_max_stream_data < base_mtu
        || options.max_data_window < options.initial_max_data
        || options.max_stream_data_window < options.initial_max_stream_data || options.max_data_window > wire::maximum
        || options.max_stream_data_window > wire::maximum)
    {
        throw std::invalid_argument("invalid QUIC flow-control window");
    }
    if (options.initial_max_streams_bidi > (std::uint64_t{1} << 60)
        || options.initial_max_streams_uni > (std::uint64_t{1} << 60))
    {
        throw std::invalid_argument("invalid QUIC initial stream limit");
    }
    if (options.min_ack_delay
        && (options.min_ack_delay->count() <= 0 || *options.min_ack_delay > std::chrono::milliseconds(max_ack_delay)))
    {
        throw std::invalid_argument("invalid QUIC min_ack_delay");
    }
    if (options.initial_max_path_id && *options.initial_max_path_id > max_additional_paths)
    {
        throw std::invalid_argument("native QUIC supports up to eight additional paths");
    }
    if (mode == role::server)
    {
        // The server checks of TLS over TCP. Public listeners also build a server handshake for this
        // (listener_base); checking here covers every host of the core, the simulator's nodes too, where each
        // handshake would otherwise fail on its own and clients would time out.
        tls::validate_server(settings);
    }
    if (settings.alpn.empty())
    {
        settings.alpn = {"pace-quic"};
    }
    std::size_t size = 0;
    for (const auto& value : settings.alpn)
    {
        if (value.empty() || value.size() > 255)
        {
            throw std::invalid_argument("invalid QUIC ALPN");
        }
        size += 1 + value.size();
    }
    if (!size || size > 65535)
    {
        throw std::invalid_argument("invalid QUIC ALPN protocols");
    }
}

buffer token_store::take_token(const cache_key& key)
{
    std::scoped_lock lock(mutex);
    auto node = cached_tokens.extract(key);
    return node.empty() ? buffer{} : std::move(node.mapped());
}

void token_store::save_token(cache_key key, bytes value)
{
    // Bound the size of the token that can fit alongside a fragmented Initial.
    if (value.size() > 160)
    {
        return;
    }
    std::scoped_lock lock(mutex);
    if (cached_tokens.size() >= 64)
    {
        cached_tokens.erase(cached_tokens.begin());
    }
    cached_tokens.insert_or_assign(std::move(key), buffer(value.begin(), value.end()));
}

endpoint::endpoint(
    core_host& driver,
    port_ref first,
    std::shared_ptr<configuration> cfg,
    path_binding (*path_factory)()
)
    : host(&driver)
    , config(std::move(cfg))
    , make_path(path_factory)
    , port(std::move(first))
{
    cid_length = cid().size();
    crypto::random_bytes(reset_key);
}

endpoint::~endpoint()
{
    crypto::erase(reset_key);
}

std::uint64_t endpoint::seconds_now() const
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(now().time_since_epoch()).count()
    );
}

buffer endpoint::cid()
{
    auto id = port->cid();
    if (id.empty() || (config->mode == role::client && id.size() < 8) || id.size() > 20
        || (cid_length && id.size() != cid_length))
    {
        throw std::invalid_argument("invalid local QUIC CID length");
    }
    if (routes.contains(id) || terminal.contains(id))
    {
        throw std::invalid_argument("QUIC connection ID policy reused an active ID");
    }
    return id;
}

buffer endpoint::reset_token(bytes id) const
{
    auto result = crypto::hmac(crypto::hash::sha256, reset_key, id);
    return {result.begin(), result.begin() + 16};
}

void endpoint::check() const
{
    if (!live())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (!host->on_host())
    {
        throw std::logic_error("QUIC operation must run on its owning context");
    }
}

void endpoint::fail(const std::error_code& reason)
{
    for (const auto& [id, weak] : routes)
    {
        if (auto c = weak.lock(); c && c->open && !c->failure)
        {
            c->failure = std::make_exception_ptr(std::system_error(reason));
        }
    }
    close();
}

void endpoint::port_failed(const port_ref& socket, const std::error_code& reason)
{
    // One server socket can serve many connections. Only the client owns multiple local sockets.
    if (config->mode == role::server)
    {
        fail(reason);
        return;
    }
    for (const auto& [cid, weak] : routes)
    {
        auto c = weak.lock();
        if (!c || !c->open)
        {
            continue;
        }
        bool survivor = c->usable(0) && port != socket;
        for (const auto& [id, p] : c->paths)
        {
            survivor |= (c->usable(id) || p.validation.deadline != never) && p.validation.socket != socket;
        }
        if (!survivor)
        {
            fail(reason);
            return;
        }
        for (const auto& [id, p] : c->paths)
        {
            if (p.validation.socket == socket && !p.abandoned)
            {
                if (c->usable(id))
                {
                    c->retire_data_path(id, "socket_error");
                }
                else
                {
                    c->abandon_extra(id);
                }
            }
        }
        if (socket == port)
        {
            c->retire_data_path(0, "socket_error");
        }
        return;
    }
}

void endpoint::close()
{
    if (!std::exchange(open, false))
    {
        return;
    }
    for (const auto* p : {&draining_socket, &preferred_port, &port, &alternate})
    {
        if (*p)
        {
            (*p)->clear();
        }
    }
    for (const auto& p : extra_ports)
    {
        p->clear();
    }
    for (const auto& [id, p] : path_sockets)
    {
        p->clear();
    }
    for (const auto& route : lingering_routes)
    {
        route.socket->clear();
    }
    stop_connections();
}

namespace
{
bool holds_response(const local_port& port)
{
    for (auto i = port.packets.size(); i; --i)
    {
        if (const auto& packet = port.packets[i - 1].quic; packet && packet->response)
        {
            return true;
        }
    }
    return false;
}
} // namespace

void endpoint::retire_port(port_ref retired, stamp deadline)
{
    if (!retired || holds(*retired) || retires(*retired))
    {
        return;
    }
    // A writer at work may hold a response it took from the queue and could not write yet.
    if (open && (retired->writing || holds_response(*retired)))
    {
        retiring.emplace_back(std::move(retired), deadline);
        host->arm_endpoint(deadline);
        return;
    }
    host->release(retired);
}

void endpoint::linger(lingering_route route)
{
    const auto deadline = route.deadline;
    lingering_routes.push_back(std::move(route));
    if (!open || deadline <= now())
    {
        close_lingering();
        return;
    }
    host->arm_endpoint(deadline);
}

void endpoint::close_lingering(const connection_state* stopped)
{
    const auto time = now();
    std::vector<lingering_route> closed;
    for (auto it = lingering_routes.begin(); it != lingering_routes.end();)
    {
        auto c = it->connection.lock();
        if (open && it->deadline > time && c && c.get() != stopped)
        {
            ++it;
            continue;
        }
        closed.push_back(std::move(*it));
        it = lingering_routes.erase(it);
    }
    for (auto& route : closed)
    {
        // The connection ID the route used retires with it, unless the connection uses it still (no spare one was
        // left at the switch), another of its routes still lingers with it, or the connection has stopped.
        auto c = route.connection.lock();
        const bool shared = std::ranges::any_of(
            lingering_routes,
            [&](const auto& other) { return other.cid == route.cid && other.connection.lock() == c; }
        );
        if (c && c.get() != stopped && c->open && route.cid != c->current_id && !shared)
        {
            c->retire_peer_id(route.cid);
            c->schedule();
        }
        retire_port(std::move(route.socket), time);
    }
    if (stopped && !closed.empty() && open)
    {
        // The routes' alarm need not hold the host any longer.
        host->rearm_endpoint(next_alarm());
    }
}

stamp endpoint::next_alarm() const
{
    auto next = terminal_expiry.empty() ? never : terminal_expiry.begin()->first;
    for (const auto& route : lingering_routes)
    {
        next = std::min(next, route.deadline);
    }
    for (const auto& [p, deadline] : retiring)
    {
        next = std::min(next, deadline);
    }
    return next;
}

void endpoint::release_retired()
{
    const auto time = now();
    for (auto it = retiring.begin(); it != retiring.end();)
    {
        const auto& port = *it->first;
        if (it->second > time && (holds_response(port) || (port.writing && !port.packets.empty())))
        {
            ++it;
            continue;
        }
        auto retired = std::move(it->first);
        it = retiring.erase(it);
        host->release(retired);
    }
}

void endpoint::stop_connections()
{
    for (auto retired = std::move(retiring); auto& [p, deadline] : retired)
    {
        p->clear();
        host->release(p);
    }
    retiring.clear();
    for (auto left = std::move(lingering_routes); auto& route : left)
    {
        route.socket->clear();
        host->release(route.socket);
    }
    lingering_routes.clear();
    auto connections = std::move(routes);
    routes.clear();
    for (const auto& [id, weak] : connections)
    {
        if (auto c = weak.lock())
        {
            c->stop();
        }
    }
    terminal.clear();
    terminal_expiry.clear();
    terminal_routes = 0;
    reset_routes.clear();
    pending.clear();
    handshakes.clear();
}

void local_port::clear()
{
    packets.clear();
    jumbo_slots = 0;
    waiters.clear();
}

bool endpoint::live(
    outgoing_packet& packet,
    const local_port& socket,
    std::shared_ptr<connection_state>& c,
    bool submit
) const
{
    if (!open)
    {
        return false;
    }
    // A run of packets from one connection only needs one promotion. Keep all
    // eligibility checks per packet, including a policy change within this batch.
    // A writer's reference alone must not keep a retired owner eligible.
    if (c
        && (c.owner_before(packet.route->connection) || packet.route->connection.owner_before(c) || c.use_count() == 1))
    {
        c.reset();
        // Destroying the previous owner can write its final trace record. The
        // trace sink can synchronously close this endpoint and clear the queue.
        if (!open)
        {
            return false;
        }
    }
    if (!holds(socket) && (retiring.empty() || !retires(socket) || !packet.quic || !packet.quic->response))
    {
        return false;
    }
    if (!c)
    {
        c = packet.route->connection.lock();
    }
    if (c)
    {
        const auto id = packet.path_id;
        const bool active = id ? !c->paths.at(id).abandoned : !c->zero_abandoned;
        if (!active || (packet.path_mtu_limited && packet.payload().size() > c->send_mtu(id)))
        {
            return false;
        }
        if (!packet.quic)
        {
            return true;
        }
        const auto& quic = *packet.quic;
        if (!c->open || quic.generation != c->send_generation
            || (quic.level == kind::initial && !c->key(kind::initial).tx)
            || (!id && quic.level == kind::application && quic.purpose != packet_probe::validation
                && (quic.route_id != c->output_route_id()
                    || (quic.candidate && (!c->candidate || quic.route_id != c->candidate->id))))
            || (quic.purpose == packet_probe::mtu && c->recovery_for(id).pmtu.packet_number != quic.number))
        {
            return false;
        }
        if (quic.congestion_limited)
        {
            const auto& controller = c->controller_for(id);
            try
            {
                const auto flight = c->recovery_for(id).in_flight();
                if (flight > controller.window(controller.controller) || !open || !c->open)
                {
                    return false;
                }
            }
            catch (...)
            {
                // The writer may serve several connections. Charge a policy failure to this packet's owner.
                c->fail(std::current_exception());
                return false;
            }
        }
        // A 1-RTT ACK sealed before the writer stalled, once the handshake is confirmed: handshake flights keep
        // their packets. An ACK still unsealed takes its ACK Delay now.
        const bool unsealed = quic.needs_stamp;
        const bool stale = quic.ack_path && !unsealed && quic.level == kind::application && c->confirmed
                           && quic.stalls != c->recovery_for(id).stalls;
        if (stale || (unsealed && !c->stamp_ack(packet)))
        {
            return false;
        }
        if (submit)
        {
            c->output_submitted(quic, id);
        }
        return true;
    }
    return !packet.quic;
}

void endpoint::finish(const outgoing_packet& packet, output_result result)
{
    if (packet.quic)
    {
        if (auto c = packet.route->connection.lock())
        {
            c->output_finished(*packet.quic, packet.path_id, result);
        }
    }
}

std::size_t local_port::complete_application_prefix(std::size_t count)
{
    // sendmmsg returns an accepted prefix. Remove its matching awaiting-send entries in one
    // operation. Probes, displaced sends and encryption-level transitions retain individual callbacks.
    const auto& first = packets.front();
    if (count < 2 || !first.quic || first.quic->level != kind::application)
    {
        return 0;
    }
    auto c = first.route->connection.lock();
    if (!c || !c->open || c->send_generation != first.quic->generation)
    {
        return 0;
    }
    const auto id = first.path_id;
    auto& space = c->application_space(id);
    const auto available = std::min(count, space.awaiting_send.size());
    std::size_t bytes_sent = 0;
    std::size_t datagrams_sent = 0;
    const auto accept = [&](const outgoing_packet& packet, std::size_t index)
    {
        const auto& q = packet.quic;
        if (!q || q->level != kind::application || !q->paced || q->purpose != packet_probe::none
            || q->generation != c->send_generation || packet.path_id != id || q->number != space.awaiting_send[index]
            || c.owner_before(packet.route->connection) || packet.route->connection.owner_before(c))
        {
            return false;
        }
        bytes_sent += q->size;
        datagrams_sent += q->datagram;
        return true;
    };
    // Until the second match the single-packet path must still see the original queue.
    if (available < 2 || !accept(first, 0) || !accept(packets[1], 1))
    {
        return 0;
    }
    auto& recovery = c->recovery_for(id);
    if (recovery.stalled_since != never)
    {
        return 0; // output_submitted() must rebase the delayed flight first.
    }
    bool wake = std::exchange(recovery.batch_blocked, false);
    if (!space.sent.empty() && space.largest_ack && space.awaiting_send.front() <= *space.largest_ack)
    {
        space.loss_at = std::min(space.loss_at, c->now());
        wake = true;
    }
    // Release the accepted prefix while its metadata is hot. Nothing below
    // calls the connection until the whole prefix has been accounted for.
    std::size_t n = 0;
    const auto consume = [&](outgoing_packet& packet) noexcept
    {
        if (n >= 2 && !accept(packet, n))
        {
            return false;
        }
        jumbo_slots -= packet.extra_slots;
        recycle(packet.data);
        ++n;
        return true;
    };
#if defined(_LIBCPP_VERSION)
    while (n < available && consume(packets.front()))
    {
        packets.pop_front();
    }
#else
    packets.consume_front(available, consume);
#endif
    space.awaiting_send.erase(
        space.awaiting_send.begin(),
        space.awaiting_send.begin() + static_cast<std::ptrdiff_t>(n)
    );
    recovery.queued_bytes -= bytes_sent;
    // This prefix bypasses output_finished(). Count only DATAGRAMs the socket accepted.
    c->datagram_counts.sent += datagrams_sent;
    finished += n;
    if (wake)
    {
        // The packets are accounted for: a failure to schedule concerns this connection alone.
        try
        {
            c->schedule();
        }
        catch (...)
        {
            c->stop();
        }
    }
    return n;
}

void local_port::protect_front(std::size_t offset)
{
    constexpr std::size_t max_headers = 64;
    // The queue is stable until the provider returns. Gather the matching
    // slots with the samples to avoid a second traversal of the transmit pages.
    std::array<std::array<std::byte, 16>, max_headers> samples{};
    std::array<outgoing_packet*, max_headers> slots{};
    const auto& key = packets[offset].route->header_key;
    std::size_t count = 0;
    while (offset + count < packets.size() && count < samples.size())
    {
        auto& packet = packets[offset + count];
        if (!packet.number_offset || packet.route->header_key != key)
        {
            break;
        }
        slots[count] = &packet;
        std::ranges::copy(packet.payload().subspan(packet.number_offset + 4).first<16>(), samples[count++].begin());
    }
    crypto::packet_cipher::masks(*key, std::span(samples).first(count));
    for (std::size_t i = 0; i < count; ++i)
    {
        auto& packet = *slots[i];
        auto data = packet.region.empty() ? std::span(packet.data) : packet.region;
        const auto& mask = samples[i];
        data[0] ^= mask[0] & std::byte{31};
        // The packet number is four unaligned wire bytes. Both words are
        // native-endian, so XOR applies the original mask byte for byte.
        auto* number = data.data() + packet.number_offset;
        std::uint32_t value{};
        std::uint32_t bits{};
        std::memcpy(&value, number, sizeof(value));
        std::memcpy(&bits, mask.data() + 1, sizeof(bits));
        value ^= bits;
        std::memcpy(number, &value, sizeof(value));
        packet.number_offset = 0;
    }
}

const std::shared_ptr<send_slab>& local_port::select_slab(std::size_t size) const
{
    // Continue the last queued datagram's allocation first. Besides
    // avoiding the worker scan, this keeps a short tail next to its GSO
    // run even when an older slab could accommodate the same tail.
    static const std::shared_ptr<send_slab> empty;
    if (!packets.empty() && packets.back().route)
    {
        const auto& last = packets.back().route->slab;
        if (last && last->writer == this && size <= last->data.size() - last->used)
        {
            return last;
        }
    }

    // Reserve four ordinary slots for small queues. Two stalled packets
    // on different sockets still leave room for another two-block flight.
    static thread_local send_blocks blocks;
    send_blocks::slot* spare = nullptr;
    std::size_t owned = 0;
    for (auto& slot : std::span(blocks.slots).first<send_blocks::regular>())
    {
        auto& block = slot.slab;
        if (!block || block.use_count() == 1)
        {
            if (!spare)
            {
                spare = &slot;
            }
        }
        else if (block->writer == this)
        {
            ++owned;
            if (size <= block->data.size() - block->used)
            {
                return block;
            }
        }
    }
    if (size > sizeof(send_slab::data))
    {
        return empty;
    }
    if (!spare || owned == 2)
    {
        // A queue deeper than two full blocks otherwise falls back to
        // one allocation and one scatter entry per packet. Probe just
        // one shared slot per attempt, even if a writer is suspended.
        constexpr auto deep = 2 * (sizeof(send_slab::data) / ethernet_payload);
        if (cached_limit < 32 || packets.size() < deep || size < base_mtu || size > ethernet_payload)
        {
            return empty;
        }
        spare = &blocks.slots[send_blocks::regular + blocks.cursor];
        blocks.cursor = (blocks.cursor + 1) % send_blocks::burst;
        if (spare->slab && spare->slab.use_count() != 1)
        {
            return empty;
        }
    }
    if (!spare->slab)
    {
        spare->slab = std::make_shared_for_overwrite<send_slab>();
    }
    blocks.watch();
    spare->recent = true;
    auto& block = *spare->slab;
    block.writer = this;
    block.used = 0;
    return spare->slab;
}

std::shared_ptr<send_slab> local_port::flight_block(std::size_t size)
{
    // Backlog can exceed the reusable slots when several connections flush
    // together. Bound transient storage even if short sends or route changes
    // interrupt a run. Charge a block to a whole block's worth of queue entries.
    constexpr auto per_block = sizeof(send_slab::data) / ethernet_payload;
    if (cached_limit < 32 || packets.size() < 2 * per_block || size < base_mtu || size > ethernet_payload
        || queued - last_flight_block < per_block)
    {
        return {};
    }
    auto block = std::make_shared_for_overwrite<send_slab>();
    block->writer = this;
    last_flight_block = queued;
    return block;
}

bool endpoint::send(
    udp::endpoint to,
    buffer data,
    local_port* via,
    bool candidate_path,
    bool ect0,
    std::weak_ptr<connection_state> connection,
    std::uint32_t path_id,
    const udp::packet_info* source,
    bool path_mtu_limited,
    const std::optional<queued_packet>& quic,
    bool* filtered,
    send_slice slice,
    bool reserved
)
{
    return enqueue_packet(
        route_pin::make(std::move(to), source, std::move(connection), std::move(slice.slab)),
        std::move(data),
        via,
        candidate_path,
        ect0,
        path_id,
        path_mtu_limited,
        quic,
        filtered,
        slice.bytes,
        0,
        reserved
    );
}

bool endpoint::enqueue_packet(
    route_pin&& route,
    buffer&& data,
    local_port* via,
    bool candidate_path,
    bool ect0,
    std::uint32_t path_id,
    bool path_mtu_limited,
    const std::optional<queued_packet>& quic,
    bool* filtered,
    std::span<std::byte> region,
    std::uint8_t number_offset,
    bool reserved
)
{
    // The queue a datagram joins is its port's: the core owns it, and the host only drains it.
    auto& output = via ? *via : *port;
    auto size = region.empty() ? data.size() : region.size();
    if (!live() || (!reserved && !output.has_room(size)))
    {
        return false;
    }
    if (output.transformed)
    {
        if (!host->encode(output, data))
        {
            if (filtered)
            {
                *filtered = true;
            }
            return false;
        }
        // A transform can resize the datagram, close the endpoint or enqueue other datagrams.
        size = data.size();
        if (!open || (!reserved && !output.has_room(size)))
        {
            return false;
        }
    }
    const auto extra = local_port::extra_slots(size);
    static_assert(local_port::limit <= std::numeric_limits<decltype(outgoing_packet::extra_slots)>::max());
    // Reserved output may bypass the free-space check, but its charge still has to fit.
    if (extra >= local_port::limit)
    {
        return false;
    }
    output.packets.emplace_back(
        std::move(route),
        std::move(data),
        candidate_path,
        ect0,
        path_mtu_limited,
        number_offset,
        static_cast<std::uint16_t>(extra),
        path_id,
        quic,
        region
    );
    output.jumbo_slots += extra;
    ++output.queued;
    // An active writer drains the queue, including packets appended while
    // its previous submission is suspended. Wake only an idle port.
    if (!output.writing)
    {
        host->transmit(output);
    }
    return true;
}

void local_port::available()
{
    if (waiters.empty())
    {
        return;
    }
    auto ready = std::move(waiters);
    waiters.clear();
    for (const auto& [key, weak] : ready)
    {
        if (auto c = weak.lock())
        {
            auto& blocked = c->recovery_for(key.second).output_blocked;
            blocked.reset();
            c->schedule();
        }
    }
}

void connection_state::clear_output_waiter(std::uint32_t id)
{
    if (auto blocked = std::exchange(recovery_for(id).output_blocked, {}))
    {
        blocked->waiters.erase({this, id});
    }
}

buffer endpoint::new_token(const udp::endpoint& peer, std::uint32_t version)
{
    auto bound = peer;
    bound.port = 0;
    auto contents = buffer_of(1);
    wire::append(contents, address_token(bound, version));
    wire::integer(contents, 8, seconds_now());
    return tls::detail::ticket_keys_access::seal(*new_token_keys, contents);
}

buffer endpoint::register_reset(bytes token, const std::shared_ptr<connection_state>& c)
{
    if (token.empty())
    {
        return {};
    }
    auto index = crypto::digest(crypto::hash::sha256, token);
    auto [it, inserted] = reset_routes.try_emplace(index, c);
    if (!inserted && it->second.lock() != c)
    {
        throw wire::error(10, "reused QUIC reset token");
    }
    return index;
}

bool endpoint::handle_reset(bytes token, const udp::endpoint& peer)
{
    auto it = reset_routes.find(crypto::digest(crypto::hash::sha256, token));
    if (it == reset_routes.end())
    {
        return false;
    }
    auto c = it->second.lock();
    if (!c || !c->open
        || (!same_endpoint(c->peer, peer)
            && !std::ranges::any_of(
                c->paths,
                [&](const auto& entry)
                {
                    const auto& p = entry.second;
                    return !p.abandoned && p.validation.socket && same_endpoint(p.validation.peer, peer);
                }
            )))
    {
        return false;
    }
    c->failure = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::connection_aborted)));
    c->finish_log("remote", "stateless_reset");
    c->drain();
    return true;
}

void endpoint::retain_terminal(const connection_state& c, buffer response)
{
    // Past the limit a closed connection keeps no state: its peer's later packets draw a stateless reset.
    if (!live() || terminal_routes >= terminal_limit)
    {
        return;
    }
    auto t = std::make_shared<terminal_route>();
    const auto id = c.zero_abandoned ? c.selected_path : 0;
    auto route = c.route_for(id);
    t->peer = route.peer;
    t->socket = route.socket;
    if (route.source)
    {
        t->source = *route.source;
    }
    t->response = std::move(response);
    t->expires = now() + 3 * c.pto(true, id);
    t->next_response = now() + t->interval;
    std::vector<buffer> ids;
    ids.reserve(c.local_ids.size() + 1);
    for (const auto& [n, id] : c.local_ids)
    {
        ids.push_back(id);
    }
    if (c.server())
    {
        ids.push_back(c.retry_id.empty() ? c.original : c.retry_id);
    }
    for (const auto& [cid, pid] : c.path_cids)
    {
        ids.push_back(cid);
    }
    auto expiry = terminal_expiry.end();
    try
    {
        for (const auto& id : ids)
        {
            terminal[id] = t;
        }
        const auto expires = t->expires;
        const bool earliest = terminal_expiry.empty() || expires < terminal_expiry.begin()->first;
        expiry = terminal_expiry.emplace(expires, std::pair{ids, t});
        if (earliest)
        {
            host->arm_endpoint(expires);
        }
    }
    catch (...)
    {
        // No timer would ever remove the routes already entered, and the route is not counted.
        if (expiry != terminal_expiry.end())
        {
            terminal_expiry.erase(expiry);
        }
        forget_terminal(ids, t);
        throw;
    }
    ++terminal_routes;
    if (!c.server() && t->socket != port)
    {
        draining_socket = t->socket;
    }
}

void endpoint::on_timer()
{
    const auto time = now();
    while (!terminal_expiry.empty() && terminal_expiry.begin()->first <= time)
    {
        auto node = terminal_expiry.extract(terminal_expiry.begin());
        expire_terminal(node.mapped().first, node.mapped().second);
    }
    // A route a client left without validation closes at its deadline.
    close_lingering();
    release_retired();
    const auto next = next_alarm();
    if (next != never)
    {
        host->arm_endpoint(next);
    }
}

void endpoint::forget_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>& t)
{
    for (const auto& id : ids)
    {
        auto it = terminal.find(id);
        if (it != terminal.end() && it->second == t)
        {
            terminal.erase(it);
        }
    }
}

void endpoint::expire_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>& t)
{
    if (open)
    {
        --terminal_routes;
    }
    if (draining_socket && draining_socket == t->socket)
    {
        auto released = std::move(draining_socket);
        draining_socket.reset();
        host->release(released);
    }
    forget_terminal(ids, t);
}

void endpoint::release_path_port(std::uint32_t id)
{
    auto entry = path_sockets.extract(id);
    if (!entry.empty())
    {
        retire_port(std::move(entry.mapped()), now() + std::chrono::seconds(1));
    }
}

void endpoint::stateless_reset(
    bytes id,
    std::size_t packet_size,
    const udp::endpoint& peer,
    local_port& via,
    const udp::packet_info* arrival
)
{
    // Shorter than the packet it answers, so that two endpoints cannot reset each other forever (RFC 9000,
    // Section 10.3.3).
    buffer reset(std::min<std::size_t>(packet_size - 1, 42) - 16);
    crypto::random_bytes(reset);
    reset[0] = (reset[0] & std::byte{0x3f}) | std::byte{0x40};
    wire::append(reset, reset_token(id));
    send(peer, std::move(reset), &via, false, false, {}, 0, arrival);
}

template <bool tracing>
void endpoint::receive(
    const port_ref& ingress,
    const udp::endpoint& peer,
    bytes datagram,
    unsigned ecn,
    const udp::packet_info* arrival
)
{
    // Stateless replies run outside any connection: a connection ID policy that throws or repeats an ID, or a
    // failed allocation, costs the datagram that met it, not the listener or its reactor.
    try
    {
        dispatch<tracing>(ingress, peer, datagram, ecn, arrival);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the datagram is dropped
    {
    }
}

template <bool tracing>
void endpoint::dispatch(
    const port_ref& ingress,
    const udp::endpoint& peer,
    bytes datagram,
    unsigned ecn,
    const udp::packet_info* arrival
)
{
    const auto received = datagram.size();
    bytes first_dcid;
    bool counted = false;
    while (!datagram.empty())
    {
        wire::header h;
        try
        {
            h = wire::inspect(datagram, cid_length);
        }
        catch (const wire::error&)
        {
            return;
        }
        if (counted && !same(h.destination, first_dcid))
        {
            return;
        }
        first_dcid = h.destination;
        auto packet = datagram.first(h.size);
        datagram = datagram.subspan(h.size);
        const auto id = h.destination;
        std::shared_ptr<connection_state> c;
        if (auto it = routes.find(id); it != routes.end())
        {
            c = it->second.lock();
        }
        if (auto it = terminal.find(id); it != terminal.end())
        {
            auto& t = *it->second;
            if (!t.response.empty() && now() >= t.next_response && t.response.size() <= 3 * received
                && ingress == t.socket && same_endpoint(t.peer, peer))
            {
                send(
                    peer,
                    t.response,
                    t.socket.get(),
                    false,
                    false,
                    {},
                    0,
                    t.source.local_address.empty() ? nullptr : &t.source
                );
                t.next_response = now() + t.interval;
                t.interval *= 2;
            }
            return;
        }
        if (!c && h.type == kind::application && packet.size() >= 21 && handle_reset(packet.last(16), peer))
        {
            return;
        }
        if (!c && h.type == kind::application && packet.size() >= 21)
        {
            host->unmatched_reset(packet.last(16), peer);
        }
        if (!c && config->mode == role::server)
        {
            // The preferred port accepts packets for an already issued CID only.
            if (preferred_port && ingress == preferred_port)
            {
                return;
            }
            if ((h.type == kind::unknown
                 || (h.type == kind::initial
                     && std::ranges::find(config->versions, h.version) == config->versions.end()))
                && received >= 1200)
            {
                auto response = wire::prefix(kind::negotiation, 0, h.source, h.destination);
                for (auto version : config->versions)
                {
                    wire::integer(response, 4, version);
                }
                send(peer, std::move(response), reply_port(ingress), false, false, {}, 0, arrival);
                return;
            }
            if (h.type == kind::application && packet.size() > 21)
            {
                auto* via = reply_port(ingress);
                stateless_reset(id, packet.size(), peer, via ? *via : *port, arrival);
                return;
            }
            if (h.type != kind::initial || received < 1200)
            {
                return;
            }
            buffer odcid(id.begin(), id.end());
            buffer retry;
            bool validated = false;
            bool from_new_token = false;
            std::optional<stamp> new_token_expires;
            if (!h.token.empty())
            {
                // A Retry token binds both CIDs and the full address. NEW_TOKEN binds the IP,
                // interface scope and version and permits the client's ephemeral port to change.
                // Each kind has its own key ring and lifetime: a Retry token returns within the handshake, a NEW_TOKEN
                // on a later connection.
                const auto retry_plain = tls::detail::ticket_keys_access::open(*retry_keys, h.token);
                const auto plain =
                    retry_plain ? retry_plain : tls::detail::ticket_keys_access::open(*new_token_keys, h.token);
                if (plain && !plain->empty() && (plain->front() == std::byte{0}) == retry_plain.has_value())
                {
                    wire::reader r{*plain};
                    const bool is_retry = r.integer(1) == 0;
                    auto bound = peer;
                    if (!is_retry)
                    {
                        bound.port = 0;
                    }
                    auto address = address_token(bound, h.version);
                    if (r.rest.size() >= address.size() + 8 && same(r.take(address.size()), address))
                    {
                        const auto issued = r.integer(8);
                        const auto seconds = seconds_now();
                        const auto lifetime = static_cast<std::uint64_t>(
                            (is_retry ? retry_token_lifetime : std::chrono::seconds(new_token_lifetime)).count()
                        );
                        if (issued <= seconds && seconds - issued <= lifetime)
                        {
                            if (is_retry)
                            {
                                auto original = r.vector();
                                if (!same(r.rest, id))
                                {
                                    return;
                                }
                                odcid.assign(original.begin(), original.end());
                                retry.assign(id.begin(), id.end());
                                validated = true;
                            }
                            else
                            {
                                from_new_token = true;
                                new_token_expires = now() + std::chrono::seconds(lifetime - (seconds - issued));
                            }
                        }
                    }
                    if (is_retry && !validated)
                    {
                        return;
                    }
                }
            }
            // RFC 9287: a client may clear the fixed bit only when it returns a NEW_TOKEN from a
            // server that advertised grease_quic_bit, which this server always does.
            if ((as_uint(packet.front()) & 0x40) == 0 && !from_new_token)
            {
                return;
            }
            if (id.size() < 8 && retry.empty())
            {
                return; // A shorter Initial DCID is valid only if we issued it in Retry.
            }
            // Authenticate the first datagram before allocating persistent connection state.
            const auto authentic = [&]
            {
                auto initial = wire::protection::initial(h.version, id, false, crypto::direction::decrypt);
                try
                {
                    return initial.open(packet, h.number_offset, 0).has_value();
                }
                catch (const wire::error&)
                {
                    return false;
                }
            };
            bytes unspent_token;
            if (new_token_expires)
            {
                // A token is spent only by an Initial that authenticates, so damage in transit does not cost the
                // client its token, and only by the handshake it starts (admit()), so a client refused for want of
                // room keeps it. RFC 9000, Section 8.1.4: a NEW_TOKEN validates one handshake. A replayed one, or
                // one the full filter cannot remember, leaves the client unvalidated: the 3x anti-amplification
                // limit and the unvalidated share of the handshake table apply, and a Retry may follow.
                if (!authentic())
                {
                    return;
                }
                // The expiry is host time. tls::ticket_keys itself still reads std::chrono::steady_clock to rotate its
                // keys and to purge used tokens, so a host's clock must stay close to the steady clock.
                validated = tls::detail::ticket_keys_access::unused(*new_token_keys, h.token, *new_token_expires);
                if (validated)
                {
                    unspent_token = h.token;
                }
            }
            auto source = handshake_source_of(peer);
            const auto admission = admit(source, validated, unspent_token, new_token_expires.value_or(stamp{}));
            if (admission == admission::refuse)
            {
                refuse(h, peer, arrival, reply_port(ingress));
                return;
            }
            if (!validated && (config->retry || admission == admission::retry))
            {
                auto scid = cid();
                auto contents = buffer_of(0);
                wire::append(contents, address_token(peer, h.version));
                wire::integer(contents, 8, seconds_now());
                wire::vector(contents, id);
                wire::append(contents, scid);
                auto response = wire::prefix(kind::retry, h.version, h.source, scid);
                wire::append(response, tls::detail::ticket_keys_access::seal(*retry_keys, contents));
                wire::append(response, wire::retry_tag(h.version, id, response));
                send(peer, std::move(response), reply_port(ingress), false, false, {}, 0, arrival);
                return;
            }
            if (!new_token_expires && !authentic())
            {
                return;
            }
            c = host->make_connection(shared_from_this());
            c->peer = peer;
            if (reply_port(ingress))
            {
                c->home_port = ingress;
            }
            if (arrival)
            {
                c->local_source.local_address = arrival->local_address;
            }
            c->original = std::move(odcid);
            c->retry_id = std::move(retry);
            c->address_valid = validated;
            c->first_peer.assign(h.source.begin(), h.source.end());
            c->destination = c->first_peer;
            c->version = c->chosen = h.version;
            c->handshake_source = std::move(source);
            if (const auto timeout = config->handshake_timeout)
            {
                const auto start = now();
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(never - start);
                c->handshake_deadline = *timeout >= remaining ? never : start + *timeout;
            }
            try
            {
                c->start({});
            }
            catch (...)
            {
                // The listener checked its configuration, so this concerns one connection only.
                // Its routes hold weak references and expire with it.
                return;
            }
            routes[buffer(id.begin(), id.end())] = c;
            handshakes.push_back(c);
        }
        if (!c || !c->open)
        {
            // A connection that stopped without closing state, after an idle timeout for example, lives on for as
            // long as the application holds a handle. Tell a peer that still sends, as if the state were gone.
            if (c && h.type == kind::application && packet.size() > 21)
            {
                stateless_reset(id, packet.size(), peer, *ingress, arrival);
            }
            return;
        }
        // RFC 9000, Section 14.1: a server discards an Initial packet carried in a datagram smaller than 1200 bytes,
        // also after the first one created the connection. Packets coalesced behind it are still processed.
        if (config->mode == role::server && h.type == kind::initial && received < 1200)
        {
            continue;
        }
        const auto cid = c->path_cids.find(id);
        path_view route{ingress, peer, ecn, cid == c->path_cids.end() ? 0U : cid->second, arrival};
        if (!c->allow(route, h.type))
        {
            if constexpr (tracing)
            {
                if (c->log)
                {
                    c->log->unauthenticated_drop(h.type, packet.size(), "rejected", {});
                }
            }
            return;
        }
        if (!counted)
        {
            if (c->active(route))
            {
                c->received_bytes += received;
            }
            counted = true;
        }
        try
        {
            c->receive<tracing>(h, packet, route);
        }
        catch (...)
        {
            c->fail(std::current_exception());
            return;
        }
    }
}

endpoint::admission endpoint::admit(
    const std::string& source,
    bool& validated,
    bytes new_token,
    stamp new_token_expires
)
{
    const auto closed = [](const auto& c) { return !c->open; };
    std::erase_if(handshakes, closed);
    std::erase_if(pending, closed);
    const auto unvalidated = [&]
    {
        const auto count = std::ranges::count_if(handshakes, [](const auto& c) { return !c->address_valid; });
        return std::cmp_less(count, unvalidated_limit) && handshakes.size() < handshake_limit
                       && pending.size() < backlog_limit
                   ? admission::start
                   : admission::retry;
    };
    // In the same step as the check that found it unused, unless a listener group's other worker spent the token in
    // between: then it is a replay, and the client is unvalidated after all.
    const auto spend = [&]
    {
        if (new_token.empty()
            || tls::detail::ticket_keys_access::use_once(*new_token_keys, new_token, new_token_expires))
        {
            return true;
        }
        validated = false;
        return false;
    };
    if (!validated)
    {
        return unvalidated();
    }
    if (pending.size() >= backlog_limit)
    {
        return admission::refuse;
    }
    if (handshakes.size() < handshake_limit)
    {
        return spend() ? admission::start : unvalidated();
    }
    // Every slot holds a handshake, and this client has proved its address. Take the oldest slot of the source group
    // holding the most, if that group still holds more than this client's group would after admission, so one host
    // (or IPv6 /64) that completes Retry for many stalled handshakes cannot keep every other client out.
    std::map<std::string_view, std::size_t> counts;
    for (const auto& c : handshakes)
    {
        ++counts[c->handshake_source];
    }
    const auto heaviest = std::ranges::max_element(counts, {}, [](const auto& entry) { return entry.second; });
    const auto own = counts.find(source);
    if (heaviest->second <= (own == counts.end() ? 0 : own->second) + 1)
    {
        return admission::refuse;
    }
    if (!spend())
    {
        return unvalidated();
    }
    const auto victim = std::ranges::find_if(
        handshakes,
        [group = heaviest->first](const auto& c) { return c->handshake_source == group; }
    );
    auto evicted = std::move(*victim);
    handshakes.erase(victim);
    try
    {
        evicted->close(2, false); // CONNECTION_REFUSED
    }
    catch (...)
    {
        evicted->stop();
    }
    return admission::start;
}

void endpoint::refuse(
    const wire::header& h,
    const udp::endpoint& peer,
    const udp::packet_info* arrival,
    local_port* via
)
{
    // A stateless Initial with CONNECTION_CLOSE(CONNECTION_REFUSED) (RFC 9000, Section 5.2.2) lets a client fail at
    // once instead of retrying until its handshake times out. It is smaller than the 1200-byte datagram it answers.
    auto header = wire::prefix(kind::initial, h.version, h.source, cid());
    header.front() |= std::byte{3};
    const auto payload = wire::encode(wire::connection_close_frame{.error = 2}); // CONNECTION_REFUSED
    wire::varint(header, 0);                                                     // token
    wire::varint(header, 4 + payload.size() + 16);
    wire::integer(header, 4, 0);
    auto keys = wire::protection::initial(h.version, h.destination, true, crypto::direction::encrypt);
    send(peer, keys.seal(std::move(header), payload, 0), via, false, false, {}, 0, arrival);
}

void endpoint::handshake_complete(const std::shared_ptr<connection_state>& c)
{
    const auto it = std::ranges::find(handshakes, c);
    if (it == handshakes.end())
    {
        return;
    }
    handshakes.erase(it);
    pending.push_back(c);
    host->accept_ready();
}

connection_state::connection_state(std::shared_ptr<endpoint> socket)
    : owner(std::move(socket))
    , path(owner->make_path())
{
    const auto start = now();
    last_delivery = last_delivery_sent = start;
    idle_since = start;
    ++owner->connection_count;
}

connection_state::~connection_state()
{
    --owner->connection_count;
    clear_output_waiter();
    finish_log("local", "aborted");
    for (const auto& [n, id] : local_ids)
    {
        owner->routes.erase(id);
    }
    if (server())
    {
        owner->routes.erase(retry_id.empty() ? original : retry_id);
    }
    for (const auto& [n, cid] : peer_ids)
    {
        if (!cid.reset_index.empty())
        {
            owner->reset_routes.erase(cid.reset_index);
        }
    }
    release_extra_sockets();
    for (const auto& [id, path_id] : path_cids)
    {
        owner->routes.erase(id);
    }
    for (const auto& [path_id, p] : paths)
    {
        clear_output_waiter(path_id);
        for (const auto& [seq, cid] : p.peer_ids)
        {
            owner->reset_routes.erase(cid.reset_index);
        }
    }
    crypto::erase(tx_secret);
    crypto::erase(rx_secret);
    crypto::erase(next_secret);
}

void connection_state::check(bool established) const
{
    // The reason this connection failed says more than that its endpoint has closed since.
    if (owner->host->on_host() && failure)
    {
        std::rethrow_exception(failure);
    }
    owner->check();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    if (!open)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (established && !connected)
    {
        throw std::logic_error("incomplete QUIC handshake");
    }
}

void connection_state::finish_log(
    std::string_view side,
    std::string_view trigger,
    std::optional<std::uint64_t> code,
    bool app
)
{
    if (auto closing_log = std::move(log))
    {
        try
        {
            closing_log->flush_counters(*this);
            closing_log->closed(side, trigger, code, app);
        }
        catch (...) // NOLINT(bugprone-empty-catch): closing a trace also runs during destruction
        {
        }
    }
}

void connection_state::stop()
{
    open = false;
    clear_output_waiter();
    for (const auto& [id, p] : paths)
    {
        clear_output_waiter(id);
    }
    abandon_path();
    release_extra_sockets();
    // Closing, draining or gone: the routes it left without validation have nothing more to receive.
    owner->close_lingering(this);
    finish_log("local", "aborted");
    owner->host->disarm(*this);
    notify(true);
}

void connection_state::drain()
{
    // A server keeps closing state only for a client whose address it validated. An Initial is cheap to spoof,
    // and one that fails its handshake has drawn at most the one CONNECTION_CLOSE that close() sent.
    if (!server() || address_valid)
    {
        try
        {
            owner->retain_terminal(*this, std::move(close_packet));
        }
        catch (...) // NOLINT(bugprone-empty-catch): without closing state the peer gets stateless resets
        {
        }
    }
    stop();
}

void connection_state::abort(const std::error_code& reason)
{
    failure = std::make_exception_ptr(std::system_error(reason));
    finish_log("local", "error");
    stop();
}

void connection_state::close(std::uint64_t code, bool application, std::string_view trigger)
{
    if (!open)
    {
        return;
    }
    if (tls && owner->live())
    {
        auto level = key(kind::application).tx ? kind::application
                     : key(kind::handshake).tx ? kind::handshake
                                               : kind::initial;
        // Before 1-RTT keys an application close becomes a transport APPLICATION_ERROR (RFC 9000, Section 10.2.3).
        auto payload = wire::encode(
            application && level == kind::application ? wire::connection_close_frame{.error = code, .application = true}
                                                      : wire::connection_close_frame{.error = application ? 12 : code}
        );
        closing = true;
        if (log)
        {
            send_packet<true>(level, payload);
        }
        else
        {
            send_packet<false>(level, payload);
        }
    }
    finish_log("local", !trigger.empty() ? trigger : application ? "application" : "error", code, application);
    drain();
}

void connection_state::fail(const std::exception_ptr& exception)
{
    failure = exception;
    std::uint64_t code = 1;
    std::string_view trigger;
    try
    {
        std::rethrow_exception(exception);
    }
    catch (const wire::error& e)
    {
        code = e.code;
    }
    catch (const tls::wire::protocol_error& e)
    {
        code = 0x100 + static_cast<unsigned>(e.description);
    }
    catch (const unacknowledged&)
    {
        code = 0; // NO_ERROR: the peer broke no rule, it only acknowledged nothing.
        trigger = "unspecified";
    }
    catch (const std::exception& e)
    {
        failure = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::protocol_error), e.what()));
    }
    try
    {
        close(code, false, trigger);
    }
    catch (...)
    {
        stop();
    }
}

// The engine tests call these from another translation unit; an optimised build inlines the implicit instantiation
// away.
template void endpoint::receive<false>(const port_ref&, const udp::endpoint&, bytes, unsigned, const udp::packet_info*);
template void endpoint::receive<true>(const port_ref&, const udp::endpoint&, bytes, unsigned, const udp::packet_info*);
} // namespace pace::quic::detail
