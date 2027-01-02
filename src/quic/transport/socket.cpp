#include "net/udp_batch.hpp"
#if defined(_WIN32)
#include <winsock2.h>
#endif
#include "quic/transport/engine.hpp"
#include "quic/transport/workers.hpp"
#include "runtime/resource_limits.hpp"

namespace pace::quic::detail
{
namespace
{
// Only a socket bound to a wildcard address needs replies pinned to the address a packet reached.
bool unspecified(const udp::endpoint& local)
{
    return local.address == "0.0.0.0" || local.address == "::";
}

// The connection IDs of a listener group's worker: the policy's, with the worker's index appended as their last
// octet (a server-use octet in QUIC-LB terms), which an external load balancer decoding the policy's IDs ignores.
struct worker_issuer
{
    std::shared_ptr<void> policy;
    std::vector<std::byte> (*issue)(void*){};
    bool (*marks)(void*){};
    std::byte worker{};
    bool quic_lb{};

    static std::vector<std::byte> cid(void* p)
    {
        const auto& self = *static_cast<const worker_issuer*>(p);
        auto id = self.issue(self.policy.get());
        if (id.empty() || id.size() >= 20)
        {
            throw std::invalid_argument("a QUIC listener group needs connection IDs of 1 to 19 bytes");
        }
        // A QUIC-LB connection ID that encodes its length in its first octet counts the appended one.
        if (self.quic_lb && (as_uint(id.front()) & 31U) + 1 == id.size())
        {
            id.front() = (id.front() & std::byte{0xe0}) | static_cast<std::byte>(id.size());
        }
        id.push_back(self.worker);
        return id;
    }

    static bool can_mark(void* p)
    {
        const auto& self = *static_cast<const worker_issuer*>(p);
        return self.marks(self.policy.get());
    }
};

template <bool tracing>
task<void> receive_packets(std::weak_ptr<engine> weak, port_ref port)
{
    constexpr std::size_t datagram_capacity = 65536;
    const auto& socket = engine::binding(*port);
    try
    {
        const bool wildcard = unspecified(port->local);
        auto deliver = [&](engine& owner,
                           std::span<const std::byte> payload,
                           const udp::endpoint& peer,
                           const udp::packet_info& info)
        {
            buffer transformed;
            if (socket.decode)
            {
                transformed.assign(payload.begin(), payload.end());
                try
                {
                    if (!socket.decode(socket.state.get(), transformed))
                    {
                        return;
                    }
                }
                catch (...)
                {
                    return; // A throwing transform costs this datagram, not the socket's receive loop.
                }
                payload = transformed;
            }
            if (owner.group && owner.group->route(owner.worker, payload, peer, info))
            {
                return;
            }
            owner.receive<tracing>(
                port,
                peer,
                payload,
                info.ecn.value_or(0),
                wildcard && !info.local_address.empty() ? &info : nullptr
            );
        };
#if defined(__linux__)
        const bool ring_receives = socket.native_udp && udp::batch_access::enable_ring_receives(*socket.native_udp);
        if (socket.native_udp)
        {
            udp::batch_access::enable_gro(*socket.native_udp);
        }
        if (socket.native_udp && !ring_receives && udp::batch_access::mode() != udp::batch_mode::single)
        {
            // Budget whole slots: even a small batch must fit a full GRO aggregate in each slot.
            auto& io = socket.native_udp->context();
            const auto slots = pace::detail::limits_for(io.profile()).quic_receive_slots;
            std::array<udp::batch_input, udp::native_batch_size> inputs{};
            const auto batch = std::span(inputs).first(std::clamp<std::size_t>(slots, 1, inputs.size()));
            buffer batch_storage(batch.size() * datagram_capacity);
            for (std::size_t i = 0; i < batch.size(); ++i)
            {
                batch[i].storage = std::span(batch_storage).subspan(i * datagram_capacity, datagram_capacity);
            }
            udp::receive_batch receiver(batch);
            bool drained = false;
            std::size_t received_since_yield = 0;
            for (;;)
            {
                // A short batch consumed the available datagrams. Poll once
                // before the next recvmmsg, including on completion rings.
                if (drained)
                {
                    co_await udp::batch_access::wait_readable(*socket.native_udp);
                }
                auto count = udp::batch_access::try_receive(*socket.native_udp, receiver, wildcard);
                drained = count < batch.size();
                if (!count)
                {
                    batch[0].info = {};
                    batch[0].received = co_await socket.receive(socket.state.get(), batch[0].storage, batch[0].info);
                    count = 1;
                }
                auto owner = weak.lock();
                if (!owner || !owner->open || !owner->holds(*port))
                {
                    co_return;
                }
                for (const auto& packet : batch.first(count))
                {
                    if (packet.received.truncated)
                    {
                        continue;
                    }
                    const auto size = packet.received.size;
                    const auto segment = packet.info.segment_size ? std::size_t{packet.info.segment_size} : size;
                    for (std::size_t offset = 0; offset < size; offset += segment)
                    {
                        if (!owner->open || !owner->holds(*port))
                        {
                            co_return;
                        }
                        deliver(
                            *owner,
                            packet.storage.subspan(offset, std::min(size - offset, segment)),
                            packet.received.sender,
                            packet.info
                        );
                    }
                }
                // recvmmsg may keep succeeding without suspending under sustained traffic.
                owner.reset();
                received_since_yield += count;
                if (received_since_yield >= 64)
                {
                    received_since_yield = 0;
                    co_await io.yield();
                }
            }
        }
#endif
        buffer storage(datagram_capacity);
        for (;;)
        {
            udp::packet_info info;
            auto view = std::as_writable_bytes(std::span(storage));
            auto result = co_await socket.receive(socket.state.get(), view, info);
            auto owner = weak.lock();
            if (!owner || !owner->open || !owner->holds(*port))
            {
                co_return;
            }
            if (!result.truncated)
            {
#if defined(__linux__)
                if (ring_receives && info.segment_size)
                {
                    for (std::size_t offset = 0; offset < result.size && owner->open && owner->holds(*port);
                         offset += info.segment_size)
                    {
                        deliver(
                            *owner,
                            view.subspan(offset, std::min<std::size_t>(result.size - offset, info.segment_size)),
                            result.sender,
                            info
                        );
                    }
                    continue;
                }
#endif
                deliver(*owner, view.first(result.size), result.sender, info);
            }
        }
    }
    catch (const std::system_error& error)
    {
        if (auto owner = weak.lock(); owner && owner->open && owner->holds(*port))
        {
            owner->port_failed(port, error.code());
        }
    }
    catch (...)
    {
        // A packet I/O policy may throw anything. The socket no longer receives, as after a system error.
        if (auto owner = weak.lock(); owner && owner->open && owner->holds(*port))
        {
            owner->port_failed(port, std::make_error_code(std::errc::io_error));
        }
    }
}

struct output_submission
{
    const engine& owner;
    const local_port& port;
    outgoing_packet& packet;

    task<std::size_t> send() const
    {
        const auto& socket = engine::binding(port);
        return socket.send(
            socket.state.get(),
            packet.payload(),
            packet.route->peer,
            packet.ect0,
            packet.route->source ? &*packet.route->source : nullptr,
            {[](const void* p)
             {
                 const auto& submission = *static_cast<const output_submission*>(p);
                 return submission.owner.live(submission.packet, submission.port, true);
             },
             this,
             [](const void* p)
             {
                 const auto& outgoing = static_cast<const output_submission*>(p)->packet;
                 if (outgoing.quic)
                 {
                     if (auto c = outgoing.route->connection.lock())
                     {
                         c->output_deferred(*outgoing.quic, outgoing.path_id);
                     }
                 }
             }}
        );
    }
};

bool message_too_large(const std::error_code& error)
{
#if defined(_WIN32)
    if (error == std::error_code(WSAEMSGSIZE, std::system_category()))
    {
        return true;
    }
#endif
    return error == std::errc::message_size;
}

// Errors that describe the network or the host's buffers at this moment, not the socket: a later send may
// succeed, so recovery treats the datagram as lost in transit.
bool transient_send_error(const std::error_code& error)
{
#if defined(_WIN32)
    constexpr std::array
        native{WSAENOBUFS, WSAENETUNREACH, WSAEHOSTUNREACH, WSAEHOSTDOWN, WSAENETDOWN, WSAECONNRESET, WSAENETRESET};
#else
    // Neither has a std::errc name: an ARP or neighbour discovery failure on BSD and Darwin, and a machine off
    // the network on Linux.
    constexpr std::array native{
#if defined(EHOSTDOWN)
        EHOSTDOWN,
#endif
#if defined(ENONET)
        ENONET,
#endif
        EHOSTUNREACH
    };
#endif
    if (std::ranges::any_of(native, [&](int code) { return error == std::error_code(code, std::system_category()); }))
    {
        return true;
    }
    constexpr std::array codes{
        std::errc::no_buffer_space,
        std::errc::not_enough_memory,
        std::errc::resource_unavailable_try_again,
        std::errc::network_unreachable,
        std::errc::host_unreachable,
        std::errc::network_down,
        std::errc::address_not_available,
        std::errc::operation_not_permitted,
        std::errc::connection_refused,
        std::errc::connection_reset
    };
    return std::ranges::any_of(codes, [&](std::errc code) { return error == code; });
}

// The transient errors that concern this host's own resources and say nothing about the route to the peer.
bool local_resource_error(const std::error_code& error)
{
#if defined(_WIN32)
    if (error == std::error_code(WSAENOBUFS, std::system_category()))
    {
        return true;
    }
#endif
    return error == std::errc::no_buffer_space || error == std::errc::not_enough_memory
           || error == std::errc::resource_unavailable_try_again;
}

#if defined(__linux__)
// Several connections can have paced batches ready. At two turns of
// backlog, drain up to a quarter of the port queue before yielding.
// This only bounds writer work and never grants additional send credit.
std::size_t turn_budget(const engine& owner, const local_port& port, udp::batch_mode mode)
{
    if (mode != udp::batch_mode::offload || owner.connection_count <= 1 || (owner.group && owner.group->single_socket))
    {
        return udp::max_gso_segments;
    }
    const auto batches = port.packets.size() >= 8 * udp::max_gso_segments ? 16U : 4U;
    return batches * udp::max_gso_segments;
}

std::size_t send_batch(
    engine& owner,
    local_port& port,
    udp::batch_mode mode,
    std::size_t budget = udp::max_gso_segments
)
{
    const auto& socket = engine::binding(port);
    // live() may seal a packet whose ACK Delay waited for the socket.
    auto& packets = port.packets;
    if (!socket.native_udp)
    {
        return 0;
    }
    const auto describe = [&](const outgoing_packet& packet) -> udp::batch_output
    {
        return {
            packet.payload(),
            &packet.route->peer,
            packet.route->source ? &*packet.route->source : nullptr,
            packet.ect0 && socket.can_mark(socket.state.get()),
            packet.path_mtu_limited,
            packet.route->slab.get()
        };
    };
    const auto ordinary = [](const outgoing_packet& p)
    {
        return !p.path_id && p.path_mtu_limited && !p.number_offset && !p.region.empty() && p.quic
               && p.quic->level == kind::application && p.quic->purpose == packet_probe::none
               && p.quic->congestion_limited && !p.quic->candidate && !p.quic->response && !p.quic->ack_path
               && !p.quic->needs_stamp;
    };
    udp::send_batch batch;
    const bool offload = mode == udp::batch_mode::offload;
    std::shared_ptr<connection_state> current;
    while (batch.size() < packets.size())
    {
        const auto count = batch.size();
        if (count == budget || (!offload && count == udp::native_batch_size))
        {
            break;
        }
        auto& packet = packets[count];
        if (packet.number_offset)
        {
            if (!count || !offload)
            {
                break;
            }
            try
            {
                // Never mix protection contexts. A UDP batch can still contain
                // several independently prepared groups in queue order.
                port.protect_front(count);
            }
            catch (...)
            {
                // Submit the ready prefix first. The normal writer charges a persistent
                // provider failure to the affected connection when it reaches the front.
                break;
            }
        }
        if (!owner.live(packet, port, current))
        {
            // Reporting a policy failure can close the engine from its trace callback and clear the queue.
            if (!owner.open || !owner.holds(port))
            {
                return 0;
            }
            break;
        }
        if (!batch.append(describe(packet), offload))
        {
            break;
        }
        // No callback or suspension in this run. The first live() established
        // eligibility on the primary path. For built-in controllers the window
        // is a pure read, and a native socket's ECN capability is stable until
        // submission. Custom controllers still run live() for every packet.
        const auto limit = std::min(packets.size(), budget);
        if (offload && count + 1 < limit && current && current->path.builtin_window() && ordinary(packet))
        {
            batch.extend_contiguous(
                limit,
                [&](std::size_t i, const std::byte* end, std::size_t size)
                {
                    // One immutable route pins the same owner, slab and addresses.
                    // Recheck the generation, route ID, mark, MTU-sized slice and
                    // outside ownership for each slot. Resume live() at any break.
                    const auto& next = packets[i];
                    return next.route == packet.route && next.ect0 == packet.ect0 && next.region.data() == end
                           && next.region.size() == size && ordinary(next)
                           && next.quic->generation == packet.quic->generation
                           && next.quic->route_id == packet.quic->route_id && current.use_count() > 1;
                }
            );
        }
        if (packet.quic && packet.quic->level == kind::handshake && current && !current->server()
            && current->key(kind::initial).tx)
        {
            break; // Completing this write discards Initial keys before preparing another batch.
        }
    }
    try
    {
        if (batch.size())
        {
            const auto sent = udp::batch_access::try_send(*socket.native_udp, batch);
            if (sent || !batch.segmented())
            {
                return sent;
            }
            // No message left the socket queue. Rebuild just the prefix
            // that fits a plain sendmmsg, only on this offload fallback.
            udp::send_batch plain;
            for (std::size_t i = 0; i < std::min(udp::native_batch_size, batch.size()); ++i)
            {
                if (!plain.append(describe(packets[i]), false))
                {
                    break;
                }
            }
            return udp::batch_access::try_send(*socket.native_udp, plain);
        }
    }
    catch (const std::system_error&)
    {
        // Per-packet send below applies the policy's source, ECN, and error handling.
        return 0;
    }
    return 0;
}

void complete_sent(engine& owner, local_port& output, std::size_t count)
{
    for (std::size_t i = 0; i < count && owner.open;)
    {
        if (const auto completed = output.complete_application_prefix(count - i))
        {
            i += completed;
            continue;
        }
        ++i;
        // Completing a Handshake write can emit a trace event that closes the engine.
        auto& packet = output.packets.front();
        auto metadata = packet.quic;
        auto route = std::move(packet.route);
        const auto id = packet.path_id;
        output.jumbo_slots -= packet.extra_slots;
        output.recycle(packet.data);
        output.packets.pop_front();
        ++output.finished;
        if (metadata)
        {
            if (auto c = route->connection.lock())
            {
                // The socket has taken the whole batch. A connection that throws while it records its packet
                // fails alone; the packets behind it are still completed as sent.
                try
                {
                    c->output_submitted(*metadata, id);
                    c->output_finished(*metadata, id, output_result::sent);
                }
                catch (...)
                {
                    try
                    {
                        c->fail(std::current_exception());
                    }
                    catch (...)
                    {
                        c->stop();
                    }
                }
            }
        }
    }
    output.available();
    owner.sent.notify();
}

#endif

bool protect_ready(engine& owner, local_port& output)
{
    if (!output.packets.front().number_offset)
    {
        return true;
    }
    try
    {
        output.protect_front();
        return true;
    }
    catch (...)
    {
        // No bytes from this group reached UDP. Charge a provider failure to the packet's connection.
        auto packet = std::move(output.packets.front());
        output.jumbo_slots -= packet.extra_slots;
        output.packets.pop_front();
        ++output.finished;
        if (auto c = packet.route->connection.lock())
        {
            c->fail(std::current_exception());
        }
        endpoint::finish(packet, output_result::failed);
        output.available();
        owner.sent.notify();
        return false;
    }
}

// The first worker of a single-socket group sends what its relay workers handed over, one datagram at a time, and
// tells each worker what became of its packets.
task<void> send_relayed(engine& owner, const port_ref& socket)
{
    const auto& binding = engine::binding(*socket);
    for (auto& packet : owner.group->take_relayed(64))
    {
        auto result = output_result::sent;
        // The first worker's transform applies, as to everything its socket sends; a datagram it drops is as lost.
        if (!owner.open)
        {
            result = output_result::failed;
        }
        else if (!socket->transformed || owner.encode(*socket, packet.payload))
        {
            try
            {
                (void)co_await binding.send(
                    binding.state.get(),
                    packet.payload,
                    packet.peer,
                    packet.ect0,
                    packet.source ? &*packet.source : nullptr,
                    {}
                );
            }
            catch (const std::system_error& error)
            {
                result = message_too_large(error.code()) ? output_result::too_large
                         : error.code() == std::errc::operation_canceled || error.code() == std::errc::timed_out
                             ? output_result::interrupted
                             : output_result::failed;
            }
            catch (...)
            {
                result = output_result::failed;
            }
        }
        owner.group->settle(std::move(packet), result);
    }
}

task<void> send_packets(std::shared_ptr<engine> owner, port_ref socket)
{
    auto& output = *socket;
#if defined(__linux__)
    const auto mode = output.batched ? udp::batch_access::mode() : udp::batch_mode::single;
    auto first = output.finished;
    auto budget = turn_budget(*owner, output, mode);
#endif
    // A relay worker's packet at the head of the queue was deferred while the first worker's socket was full.
    bool head_deferred = false;
    for (;;)
    {
        try
        {
            const auto relays = [&]
            {
                return owner->group && owner->group->single_socket && owner->worker == 0 && socket == owner->port
                       && owner->group->pending_relays.load(std::memory_order_relaxed) != 0;
            };
            while (owner->open && (!output.packets.empty() || relays()))
            {
#if defined(__linux__)
                // Count the whole settled prefix, including invalidations and
                // single-packet fallbacks that can complete without suspending.
                if (mode != udp::batch_mode::single && output.finished - first >= budget)
                {
                    co_await owner->io.yield();
                    first = output.finished;
                    budget = turn_budget(*owner, output, mode);
                    continue; // The socket may have closed while suspended.
                }
#endif
                if (relays())
                {
                    co_await send_relayed(*owner, socket);
                    if (output.packets.empty())
                    {
                        continue;
                    }
                }
                if (!protect_ready(*owner, output))
                {
                    head_deferred = false; // The head failed and left.
                    continue;
                }
                if (owner->relay && owner->group->relay_full(owner->worker))
                {
                    // The first worker's socket holds as many of this worker's packets as it may: to this worker it
                    // is a socket that would block. As there, the packet at the head is checked and deferred, which
                    // starts its path's stall bookkeeping; it is checked again when it leaves.
                    if (owner->io.stopped())
                    {
                        break;
                    }
                    if (!head_deferred)
                    {
                        auto& head = output.packets.front();
                        if (!owner->live(head, output, true))
                        {
                            auto packet = std::move(output.packets.front());
                            output.jumbo_slots -= packet.extra_slots;
                            output.packets.pop_front();
                            output.available();
                            endpoint::finish(packet, output_result::invalidated);
                            output.recycle(packet.data);
                            ++output.finished;
                            owner->sent.notify();
                            continue;
                        }
                        if (const auto& quic = head.quic)
                        {
                            if (auto c = head.route->connection.lock())
                            {
                                c->output_deferred(*quic, head.path_id);
                            }
                        }
                        head_deferred = true;
                        owner->group->relay_waits.fetch_add(1, std::memory_order_relaxed);
                    }
                    co_await owner->sent.wait();
                    continue;
                }
#if defined(__linux__)
                if (mode != udp::batch_mode::single)
                {
                    const auto settled = static_cast<std::size_t>(output.finished - first);
                    if (output.jumbo_slots)
                    {
                        budget = std::min(budget, settled + udp::max_gso_segments);
                    }
                    const auto count = send_batch(*owner, output, mode, budget - settled);
                    if (!owner->open)
                    {
                        break;
                    }
                    if (count)
                    {
                        complete_sent(*owner, output, count);
                        continue;
                    }
                }
#endif
                auto packet = std::move(output.packets.front());
                output.jumbo_slots -= packet.extra_slots;
                output.packets.pop_front();
                output.available();
                head_deferred = false;
                if (owner->relay)
                {
                    // The first worker's socket sends it, and the packet settles when that worker says what became
                    // of it.
                    const bool valid = owner->live(packet, output, true);
                    const auto payload = packet.payload();
                    if (!valid)
                    {
                        endpoint::finish(packet, output_result::invalidated);
                    }
                    else if (!owner->group->relay(
                                 {.payload = buffer(payload.begin(), payload.end()),
                                  .peer = packet.route->peer,
                                  .ect0 = packet.ect0,
                                  .source = packet.route->source,
                                  .worker = owner->worker,
                                  .connection = packet.route->connection,
                                  .path_id = packet.path_id,
                                  .quic = packet.quic}
                             ))
                    {
                        endpoint::finish(packet, output_result::failed);
                    }
                    output.recycle(packet.data);
                    ++output.finished;
                    owner->sent.notify();
                    continue;
                }
                try
                {
                    const output_submission submission{*owner, output, packet};
                    const auto sent = co_await submission.send();
                    endpoint::finish(
                        packet,
                        sent == udp::send_access::check::rejected ? output_result::invalidated : output_result::sent
                    );
                    output.recycle(packet.data);
                    ++output.finished;
                    owner->sent.notify();
                }
                catch (const std::system_error& error)
                {
                    const bool too_large = message_too_large(error.code());
                    const bool interrupted =
                        error.code() == std::errc::operation_canceled || error.code() == std::errc::timed_out;
                    endpoint::finish(
                        packet,
                        too_large     ? output_result::too_large
                        : interrupted ? output_result::interrupted
                                      : output_result::failed
                    );
                    ++output.finished;
                    owner->sent.notify();
                    if (too_large || !owner->open || !owner->holds(output))
                    {
                        continue;
                    }
                    const auto path_id = packet.path_id;
                    const auto candidate_path = packet.candidate_path;
                    if (auto c = packet.route->connection.lock();
                        c && c->multipath() && (c->has_validated_extra() || c->zero_abandoned || c->validating_extra()))
                    {
                        // A shortage of buffers says nothing about the path: output_finished() backs off. Any
                        // other error moves the data to the paths that work.
                        if (!local_resource_error(error.code()) && c->open && c->usable(path_id)
                            && (path_id || !candidate_path) && c->route_for(path_id).socket == socket)
                        {
                            c->retire_data_path(path_id, "socket_error");
                        }
                        continue;
                    }
                    // One unreachable peer must not stop a shared server port.
                    // A broken server socket also fails its receive loop.
                    if (candidate_path || socket != owner->port || owner->config->mode != role::client)
                    {
                        continue;
                    }
                    if (interrupted)
                    {
                        owner->close();
                        continue;
                    }
                    if (!transient_send_error(error.code()))
                    {
                        // The client's only socket is unusable. Its connections report why.
                        owner->fail(error.code());
                        continue;
                    }
                    // output_finished() requeued the frames and backs off, as for a datagram lost in transit: probe
                    // timeouts and the idle timeout decide. Only before the peer has answered at all, also with a
                    // Retry or a Version Negotiation, is a routing error the answer to the connection attempt, as
                    // it is for a TCP connect.
                    if (auto c = packet.route->connection.lock(); c && c->open && !c->authenticated_packet
                                                                  && c->retry_id.empty() && !c->negotiated_retry
                                                                  && !local_resource_error(error.code()))
                    {
                        c->abort(error.code());
                    }
                }
                catch (...)
                {
                    // A packet I/O policy threw something else. The datagram did not leave: recovery sends its frames
                    // again.
                    endpoint::finish(packet, output_result::failed);
                    ++output.finished;
                    owner->sent.notify();
                }
            }
            break;
        }
        catch (...)
        {
            // Nothing above expects to throw outside a send. Keep the writer, which other connections share, and
            // fail the connection at the head of the queue: its packets are then discarded as stale, without
            // touching packet numbers that may have reached the socket. A head without a live connection is
            // dropped, so a repeated failure cannot spin.
            if (owner->open && !output.packets.empty())
            {
                if (auto c = output.packets.front().route->connection.lock(); c && c->open)
                {
                    try
                    {
                        c->fail(std::current_exception());
                    }
                    catch (...)
                    {
                        c->stop();
                    }
                }
                else
                {
                    output.jumbo_slots -= output.packets.front().extra_slots;
                    output.packets.pop_front();
                    ++output.finished;
                }
            }
        }
    }
    output.packets.clear();
    output.jumbo_slots = 0;
    output.finished = output.queued;
    output.available();
    output.writing = false;
    owner->sent.notify();
}
} // namespace

socket_binding policy_factory::socket(io_context& io, udp::endpoint local, unsigned interface_index)
{
    return make_socket(io, std::move(local), interface_index);
}

connection_io::connection_io(std::shared_ptr<endpoint> owner)
    : connection_state(std::move(owner))
    , events(engine_of(*this).io)
    , incoming_stream(engine_of(*this).io)
{
    reuse_stream_windows = engine_of(*this).io.profile() != resource_profile::low_memory;
}

connection_io::~connection_io()
{
    timer.cancel();
}

port_ref engine::bind(
    io_context& io,
    policy_factory& factory,
    udp::endpoint local,
    unsigned interface_index,
    const group_member* member
)
{
    auto binding = std::make_shared<socket_binding>(factory.socket(io, local, interface_index));
    auto port = std::make_shared<local_port>(pace::detail::limits_for(io.profile()).quic_sent_buffers);
    const bool relay = member && member->group->socket_for(member->index) == group_socket::unbound;
    if (relay)
    {
        // No bound socket: the first worker's socket receives for this worker, sends for it and applies the packet
        // transform both ways.
        binding->native_udp = nullptr;
        binding->encode = nullptr;
        binding->decode = nullptr;
        port->local = std::move(local);
    }
    else
    {
        // Read once: the core never asks the socket again (documented for custom packet_io types).
        port->local = binding->local(binding->state.get());
    }
    port->can_probe_mtu = binding->can_probe_mtu;
    port->batched = binding->native_udp != nullptr;
    port->transformed = binding->encode != nullptr;
#if defined(__linux__)
    if (port->batched && port->can_probe_mtu && !port->transformed
        && udp::batch_access::mode() == udp::batch_mode::offload)
    {
        port->segment_payload_limit = udp::max_gso_payload;
    }
#endif
    port->policy = binding->state;
    port->issue_cid = binding->cid;
    port->marks_ecn = binding->can_mark;
    if (member)
    {
        port->policy = std::make_shared<worker_issuer>(worker_issuer{
            .policy = binding->state,
            .issue = binding->cid,
            .marks = binding->can_mark,
            .worker = static_cast<std::byte>(member->index),
            .quic_lb = member->group->quic_lb,
        });
        port->issue_cid = &worker_issuer::cid;
        port->marks_ecn = &worker_issuer::can_mark;
    }
    port->io = std::move(binding);
    return port;
}

engine::engine(io_context& io_context, udp::endpoint local, std::shared_ptr<configuration> cfg, policy_factory factory)
    : endpoint(*this, bind(io_context, factory, std::move(local), 0), std::move(cfg), factory.path)
    , io(io_context)
    , policies(std::move(factory))
    , events(io)
    , sent(io)
{
}

engine::engine(
    io_context& io_context,
    udp::endpoint local,
    std::shared_ptr<configuration> cfg,
    policy_factory factory,
    group_member member
)
    : endpoint(*this, bind(io_context, factory, std::move(local), 0, &member), std::move(cfg), factory.path)
    , io(io_context)
    , policies(std::move(factory))
    , events(io)
    , sent(io)
    , group(std::move(member.group))
    , worker(member.index)
{
    relay = group->socket_for(worker) == group_socket::unbound;
    retry_keys = &group->retry_keys;
    new_token_keys = &group->new_token_keys;
    reset_key = group->reset_key;
}

engine::~engine()
{
    close();
}

port_ref engine::open_port(udp::endpoint local, unsigned interface_index)
{
    if (group)
    {
        // Its connection IDs and routing belong to the group's one port.
        throw std::logic_error("a QUIC listener group's worker opens no other UDP port");
    }
    return bind(io, policies, std::move(local), interface_index);
}

void engine::start()
{
    if (!std::exchange(started, true))
    {
        listen_on(port);
    }
}

void engine::inject(std::span<const std::byte> payload, udp::endpoint peer, const udp::packet_info& info)
{
    check();
    const auto& socket = binding(*port);
    if (socket.receive || !started)
    {
        throw std::logic_error("QUIC port is not accepting external datagrams");
    }
    if (payload.empty() || payload.size() > 65535)
    {
        return;
    }
    const auto* input = reinterpret_cast<const std::byte*>(payload.data());
    buffer data(input, input + payload.size());
    if (socket.decode && !socket.decode(socket.state.get(), data))
    {
        return;
    }
    peer = canonical(peer);
    const auto* arrival = !info.local_address.empty() && unspecified(port->local) ? &info : nullptr;
    if (config->log_destination)
    {
        receive<true>(port, peer, data, info.ecn.value_or(0), arrival);
    }
    else
    {
        receive<false>(port, peer, data, info.ecn.value_or(0), arrival);
    }
}

void engine::listen_on(const port_ref& socket)
{
    if (!binding(*socket).receive || (relay && socket == port))
    {
        return;
    }
    auto self = std::static_pointer_cast<engine>(shared_from_this());
    if (config->log_destination)
    {
        io.spawn(receive_packets<true>(self, socket));
    }
    else
    {
        io.spawn(receive_packets<false>(self, socket));
    }
}

void engine::receive_forwarded(bytes payload, const udp::endpoint& peer, const udp::packet_info& info)
{
    const auto* arrival = unspecified(port->local) && !info.local_address.empty() ? &info : nullptr;
    if (config->log_destination)
    {
        receive<true>(port, peer, payload, info.ecn.value_or(0), arrival);
    }
    else
    {
        receive<false>(port, peer, payload, info.ecn.value_or(0), arrival);
    }
}

void engine::close_listener()
{
    if (!open || lingering)
    {
        return;
    }
    if (group && worker == 0 && group->linger(std::static_pointer_cast<engine>(shared_from_this())))
    {
        // The relay workers still receive and send through this socket. This worker's connections and accept() end
        // as on close(); the socket closes when the last relay worker does.
        lingering = true;
        terminal_timer.cancel();
        terminal_deadline = never;
        stop_connections();
        events.notify();
        return;
    }
    close();
}

void engine::close()
{
    if (!std::exchange(open, false))
    {
        return;
    }
    if (group)
    {
        group->close(worker);
    }
    const auto close_binding = [](const port_ref& socket)
    {
        socket->clear();
        const auto& s = binding(*socket);
        s.close(s.state.get());
    };
    if (draining_socket)
    {
        close_binding(draining_socket);
        draining_socket.reset();
    }
    if (preferred_port)
    {
        close_binding(preferred_port);
    }
    for (const auto& socket : extra_ports)
    {
        close_binding(socket);
    }
    close_binding(port);
    if (alternate)
    {
        close_binding(alternate);
        alternate.reset();
    }
    for (const auto& [id, socket] : path_sockets)
    {
        socket->clear();
    }
    terminal_timer.cancel();
    terminal_deadline = never;
    events.notify();
    sent.notify();
    stop_connections();
}

void engine::flush(connection_state& c)
{
    if (c.log)
    {
        c.flush<true>();
        return;
    }
#if defined(__linux__)
    // Assemble the flight first. When this worker owns an idle native writer it can submit one
    // nonblocking batch here, after every packet has entered recovery. A busy socket keeps its writer.
    const auto mode = udp::batch_access::mode();
    if (connection_count == 1 && binding(*c.primary_port()).native_udp && !c.primary_port()->writing
        && mode != udp::batch_mode::single)
    {
        const auto socket = c.primary_port(); // A policy callback can replace the active path during flush.
        auto& output = *socket;
        output.writing = true;
        try
        {
            c.flush<false>();
            if (open && !output.packets.empty() && protect_ready(*this, output))
            {
                if (const auto count = send_batch(*this, output, mode))
                {
                    complete_sent(*this, output, count);
                }
            }
        }
        catch (...)
        {
            c.fail(std::current_exception());
        }
        if (open && !io.stopped() && !output.packets.empty())
        {
            io.spawn(send_packets(std::static_pointer_cast<engine>(shared_from_this()), socket));
        }
        else
        {
            output.writing = false;
        }
        return;
    }
#endif
    c.flush<false>();
}

stamp engine::now() const
{
    return clock::now();
}

std::chrono::system_clock::time_point engine::wall_clock() const
{
    return std::chrono::system_clock::now();
}

bool engine::running() const
{
    return !io.stopped();
}

bool engine::on_host() const
{
    return io_context::current() == &io;
}

std::shared_ptr<connection_state> engine::make_connection(std::shared_ptr<endpoint> owner)
{
    return std::make_shared<connection_io>(std::move(owner));
}

bool engine::defer(connection_state& c)
{
    io.post(
        [weak = c.weak_from_this()]
        {
            if (auto self = weak.lock())
            {
                self->run_scheduled([&] { engine_of(*self).flush(*self); });
            }
        }
    );
    return true;
}

void engine::arm(connection_state& c, stamp deadline)
{
    auto& timer = io_of(c).timer;
    timer.cancel();
    timer = io.call_at(
        deadline,
        [weak = c.weak_from_this()]
        {
            if (auto self = weak.lock(); self && self->open)
            {
                self->on_timer();
            }
        }
    );
}

void engine::disarm(connection_state& c)
{
    io_of(c).timer.cancel();
}

void engine::notify(connection_state& c, bool incoming_stream)
{
    auto& handles = io_of(c);
    if (incoming_stream)
    {
        handles.incoming_stream.notify();
    }
    handles.events.notify();
}

void engine::accept_ready()
{
    events.notify();
}

void engine::arm_endpoint(stamp deadline)
{
    // An earlier alarm stays armed: when it runs, the endpoint rearms for its next expiry.
    if (deadline >= terminal_deadline)
    {
        return;
    }
    terminal_timer.cancel();
    terminal_deadline = deadline;
    // The alarm holds the engine, as each closing route's timer did: a client whose application dropped the
    // connection keeps its socket and closing state for three probe timeouts, to repeat a lost CONNECTION_CLOSE.
    // close() cancels it.
    terminal_timer = io.call_at(
        deadline,
        [self = std::static_pointer_cast<engine>(shared_from_this())]
        {
            if (self->open)
            {
                self->terminal_deadline = never;
                self->on_timer();
            }
        }
    );
}

void engine::rearm_endpoint(stamp deadline)
{
    terminal_timer.cancel();
    terminal_deadline = never;
    if (deadline != never)
    {
        arm_endpoint(deadline);
    }
}

bool engine::encode(const local_port& socket, buffer& data)
{
    const auto& s = binding(socket);
    return s.encode(s.state.get(), data);
}

void engine::transmit(local_port& socket)
{
    if (!std::exchange(socket.writing, true))
    {
        io.spawn(send_packets(std::static_pointer_cast<engine>(shared_from_this()), socket.shared_from_this()));
    }
}

void engine::release(const port_ref& socket)
{
    if (socket && !holds(*socket))
    {
        const auto& s = binding(*socket);
        s.close(s.state.get());
    }
}

void engine::unmatched_reset(bytes token, const udp::endpoint& peer)
{
    if (group)
    {
        group->probe_reset(worker, token, peer);
    }
}

std::optional<std::size_t> engine::interface_mtu(
    const local_port& socket,
    const udp::endpoint& peer,
    const udp::packet_info* source
)
{
#if defined(__linux__)
    if (const auto* native = binding(socket).native_udp)
    {
        if (const auto size = udp::batch_access::interface_mtu(*native, peer, source))
        {
            return size;
        }
    }
#else
    (void)socket;
    (void)peer;
    (void)source;
#endif
    return std::nullopt;
}
} // namespace pace::quic::detail
