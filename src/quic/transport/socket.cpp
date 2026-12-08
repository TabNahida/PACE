#include "net/socket_address.hpp"
#include "net/udp_batch.hpp"
#if defined(_WIN32)
#include <winsock2.h>
#endif
#include "crypto/packet_cipher.hpp"
#include "quic/transport/state.hpp"
#include "tls/ticket_state.hpp"
#include "tls/wire.hpp"

namespace pace::quic::detail
{
namespace
{
buffer address_token(const udp::endpoint& peer, std::uint32_t version)
{
    auto out = crypto::detail::copy(crypto::detail::text(peer.address));
    out.push_back(std::byte{0});
    wire::integer(out, 4, peer.scope_id);
    wire::integer(out, 2, peer.port);
    wire::integer(out, 4, version);
    return out;
}

std::uint64_t seconds_now()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(clock::now().time_since_epoch()).count()
    );
}

// Only a socket bound to a wildcard address needs replies pinned to the address a packet reached.
bool unspecified(const udp::endpoint& local)
{
    return local.address == "0.0.0.0" || local.address == "::";
}

// The group a client's handshake counts against in engine::admit: its IPv4 address, or the /64 prefix of an IPv6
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

template <bool tracing>
task<void> receive_packets(std::weak_ptr<engine> weak, socket_binding port)
{
    buffer storage(65536);
    try
    {
        const bool wildcard = unspecified(port.local(port.state.get()));
        auto deliver = [&](engine& owner,
                           std::span<const std::byte> payload,
                           const udp::endpoint& peer,
                           const udp::packet_info& info)
        {
            buffer transformed;
            if (port.decode)
            {
                transformed.assign(payload.begin(), payload.end());
                try
                {
                    if (!port.decode(port.state.get(), transformed))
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
            owner.receive<tracing>(
                port,
                peer,
                payload,
                info.ecn.value_or(0),
                wildcard && !info.local_address.empty() ? &info : nullptr
            );
        };
#if defined(__linux__)
        const bool ring_receives = port.native_udp && udp::batch_access::enable_ring_receives(*port.native_udp);
        if (port.native_udp)
        {
            udp::batch_access::enable_gro(*port.native_udp);
        }
        if (port.native_udp && !ring_receives && udp::batch_access::mode() != udp::batch_mode::single)
        {
            std::vector<std::byte> batch_storage(storage.size() * udp::native_batch_size);
            std::array<udp::batch_input, udp::native_batch_size> batch{};
            for (std::size_t i = 0; i < batch.size(); ++i)
            {
                batch[i].storage = std::span(batch_storage).subspan(i * storage.size(), storage.size());
            }
            udp::receive_batch receiver(batch);
            const bool readiness = port.native_udp->context().backend() == io_backend::epoll;
            bool drained = false;
            std::size_t received_since_yield = 0;
            for (;;)
            {
                if (readiness && drained)
                {
                    co_await udp::batch_access::wait_readable(*port.native_udp);
                }
                auto count = udp::batch_access::try_receive(*port.native_udp, receiver, wildcard);
                drained = count < batch.size();
                if (!count)
                {
                    batch[0].info = {};
                    batch[0].received = co_await port.receive(port.state.get(), batch[0].storage, batch[0].info);
                    count = 1;
                }
                auto owner = weak.lock();
                if (!owner || !owner->open || !owner->holds(port))
                {
                    co_return;
                }
                for (const auto& packet : std::span(batch).first(count))
                {
                    if (packet.received.truncated)
                    {
                        continue;
                    }
                    const auto size = packet.received.size;
                    const auto segment = packet.info.segment_size ? std::size_t{packet.info.segment_size} : size;
                    for (std::size_t offset = 0; offset < size; offset += segment)
                    {
                        if (!owner->open || !owner->holds(port))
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
                    co_await port.native_udp->context().yield();
                }
            }
        }
#endif
        for (;;)
        {
            udp::packet_info info;
            auto view = std::as_writable_bytes(std::span(storage));
            auto result = co_await port.receive(port.state.get(), view, info);
            auto owner = weak.lock();
            if (!owner || !owner->open || !owner->holds(port))
            {
                co_return;
            }
            if (!result.truncated)
            {
#if defined(__linux__)
                if (ring_receives && info.segment_size)
                {
                    for (std::size_t offset = 0; offset < result.size && owner->open && owner->holds(port);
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
        if (auto owner = weak.lock(); owner && owner->open && owner->holds(port))
        {
            owner->socket_failed(port, error.code());
        }
    }
    catch (...)
    {
        // A packet I/O policy may throw anything. The socket no longer receives, as after a system error.
        if (auto owner = weak.lock(); owner && owner->open && owner->holds(port))
        {
            owner->socket_failed(port, std::make_error_code(std::errc::io_error));
        }
    }
}

bool outgoing_live(
    const engine& owner,
    const outgoing_packet& packet,
    const socket_binding& socket,
    bool submit = false
)
{
    if (!owner.open || !owner.holds(socket))
    {
        return false;
    }
    if (auto c = packet.connection.lock())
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
                if (c->recovery_for(id).in_flight() > controller.window(controller.controller))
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
        if (submit)
        {
            c->output_submitted(quic, id);
        }
        return true;
    }
    return !packet.quic;
}

void finish_output(const outgoing_packet& packet, output_result result)
{
    if (packet.quic)
    {
        if (auto c = packet.connection.lock())
        {
            c->output_finished(*packet.quic, packet.path_id, result);
        }
    }
}

struct output_submission
{
    const engine& owner;
    const socket_binding& socket;
    outgoing_packet& packet;

    task<std::size_t> send() const
    {
        return socket.send(
            socket.state.get(),
            packet.payload(),
            std::move(packet.peer),
            packet.ect0,
            packet.source ? &*packet.source : nullptr,
            {[](const void* p)
             {
                 const auto& submission = *static_cast<const output_submission*>(p);
                 return outgoing_live(submission.owner, submission.packet, submission.socket, true);
             },
             this,
             [](const void* p)
             {
                 const auto& outgoing = static_cast<const output_submission*>(p)->packet;
                 if (outgoing.quic)
                 {
                     if (auto c = outgoing.connection.lock())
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
std::size_t send_batch(engine& owner, const socket_binding& socket, udp::batch_mode mode)
{
    const auto& packets = socket.output->packets;
    if (!socket.native_udp)
    {
        return 0;
    }
    std::array<udp::batch_output, udp::max_gso_segments> batch;
    std::size_t count = 0;
    for (const auto& packet : packets)
    {
        if (count == batch.size() || packet.slice.header_key)
        {
            break;
        }
        if (!outgoing_live(owner, packet, socket))
        {
            // Reporting a policy failure can close the engine from its trace callback and clear the queue.
            if (!owner.open || !owner.holds(socket))
            {
                return 0;
            }
            break;
        }
        const bool marked = packet.ect0 && socket.can_mark(socket.state.get());
        batch[count++] = {
            packet.payload(),
            &packet.peer,
            packet.source ? &*packet.source : nullptr,
            marked,
            packet.path_mtu_limited,
            packet.slice.slab.get()
        };
        if (const auto c = packet.quic && packet.quic->level == kind::handshake ? packet.connection.lock() : nullptr;
            c && !c->server() && c->key(kind::initial).tx)
        {
            break; // Completing this write discards Initial keys before preparing another batch.
        }
    }
    try
    {
        auto ready = std::span(batch).first(count);
        if (count > 1 && mode == udp::batch_mode::offload)
        {
            if (const auto sent = udp::batch_access::try_send(*socket.native_udp, ready, true))
            {
                return sent;
            }
        }
        if (count != 0)
        {
            return udp::batch_access::try_send(*socket.native_udp, ready, false);
        }
    }
    catch (const std::system_error&)
    {
        // Per-packet send below applies the policy's source, ECN, and error handling.
        return 0;
    }
    return 0;
}

void complete_sent(engine& owner, socket_output& output, std::size_t count)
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
        auto connection = std::move(packet.connection);
        const auto id = packet.path_id;
        output.jumbo_slots -= packet.extra_slots;
        output.recycle(packet.data);
        output.packets.pop_front();
        ++output.finished;
        if (metadata)
        {
            if (auto c = connection.lock())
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

bool protect_ready(engine& owner, socket_output& output)
{
    if (!output.packets.front().slice.header_key)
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
        if (auto c = packet.connection.lock())
        {
            c->fail(std::current_exception());
        }
        finish_output(packet, output_result::failed);
        output.available();
        owner.sent.notify();
        return false;
    }
}

task<void> send_packets(std::shared_ptr<engine> owner, socket_binding socket)
{
    auto& output = *socket.output;
#if defined(__linux__)
    const auto mode = udp::batch_access::mode();
    std::size_t sent_since_yield = 0;
#endif
    for (;;)
    {
        try
        {
            while (owner->open && !output.packets.empty())
            {
                if (!protect_ready(*owner, output))
                {
                    continue;
                }
#if defined(__linux__)
                if (mode != udp::batch_mode::single)
                {
                    const auto count = send_batch(*owner, socket, mode);
                    if (!owner->open)
                    {
                        break;
                    }
                    if (count)
                    {
                        complete_sent(*owner, output, count);
                        sent_since_yield += count;
                        if (sent_since_yield >= 64)
                        {
                            sent_since_yield = 0;
                            co_await owner->io.yield();
                        }
                        continue;
                    }
                }
#endif
                auto packet = std::move(output.packets.front());
                output.jumbo_slots -= packet.extra_slots;
                output.packets.pop_front();
                output.available();
                try
                {
                    const output_submission submission{*owner, socket, packet};
                    const auto sent = co_await submission.send();
                    finish_output(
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
                    finish_output(
                        packet,
                        too_large     ? output_result::too_large
                        : interrupted ? output_result::interrupted
                                      : output_result::failed
                    );
                    ++output.finished;
                    owner->sent.notify();
                    if (too_large || !owner->open || !owner->holds(socket))
                    {
                        continue;
                    }
                    const auto path_id = packet.path_id;
                    const auto candidate_path = packet.candidate_path;
                    if (auto c = packet.connection.lock();
                        c && c->multipath() && (c->has_validated_extra() || c->zero_abandoned || c->validating_extra()))
                    {
                        // A shortage of buffers says nothing about the path: output_finished() backs off. Any
                        // other error moves the data to the paths that work.
                        if (!local_resource_error(error.code()) && c->open && c->usable(path_id)
                            && (path_id || !candidate_path) && c->route_for(path_id).socket.state == socket.state)
                        {
                            c->retire_data_path(path_id, "socket_error");
                        }
                        continue;
                    }
                    // One unreachable peer must not stop a shared server port.
                    // A broken server socket also fails its receive loop.
                    if (candidate_path || socket.state != owner->port.state || owner->config->mode != role::client)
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
                    if (auto c = packet.connection.lock(); c && c->open && !c->authenticated_packet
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
                    finish_output(packet, output_result::failed);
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
                if (auto c = output.packets.front().connection.lock(); c && c->open)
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
    auto binding = make_socket(io, std::move(local), interface_index);
    binding.output = std::make_shared<socket_output>();
    return binding;
}

engine::engine(io_context& io_context, udp::endpoint local, std::shared_ptr<configuration> cfg, policy_factory factory)
    : io(io_context)
    , config(std::move(cfg))
    , policies(std::move(factory))
    , port(policies.socket(io, std::move(local)))
    , events(io)
    , sent(io)
{
    cid_length = cid().size();
    crypto::random_bytes(reset_key);
}

engine::~engine()
{
    close();
    crypto::erase(reset_key);
}

buffer engine::cid()
{
    auto id = port.cid(port.state.get());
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

buffer engine::reset_token(bytes id) const
{
    auto result = crypto::hmac(crypto::hash::sha256, reset_key, id);
    return {result.begin(), result.begin() + 16};
}

void engine::check() const
{
    if (!open || io.stopped())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (io_context::current() != &io)
    {
        throw std::logic_error("QUIC operation must run on its owning context");
    }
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
    if (port.receive || !started)
    {
        throw std::logic_error("QUIC port is not accepting external datagrams");
    }
    if (payload.empty() || payload.size() > 65535)
    {
        return;
    }
    const auto* input = reinterpret_cast<const std::byte*>(payload.data());
    buffer data(input, input + payload.size());
    if (port.decode && !port.decode(port.state.get(), data))
    {
        return;
    }
    peer = canonical(peer);
    const auto* arrival = !info.local_address.empty() && unspecified(port.local(port.state.get())) ? &info : nullptr;
    if (config->log_destination)
    {
        receive<true>(port, peer, data, info.ecn.value_or(0), arrival);
    }
    else
    {
        receive<false>(port, peer, data, info.ecn.value_or(0), arrival);
    }
}

void engine::listen_on(const socket_binding& socket)
{
    if (!socket.receive)
    {
        return;
    }
    if (config->log_destination)
    {
        io.spawn(receive_packets<true>(weak_from_this(), socket));
    }
    else
    {
        io.spawn(receive_packets<false>(weak_from_this(), socket));
    }
}

void engine::fail(const std::error_code& reason)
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

void engine::socket_failed(const socket_binding& socket, const std::error_code& reason)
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
        bool survivor = c->usable(0) && port.state != socket.state;
        for (const auto& [id, p] : c->paths)
        {
            survivor |= (c->usable(id) || p.validation.deadline != never) && p.validation.socket.state != socket.state;
        }
        if (!survivor)
        {
            fail(reason);
            return;
        }
        for (const auto& [id, p] : c->paths)
        {
            if (p.validation.socket.state == socket.state && !p.abandoned)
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
        if (socket.state == port.state)
        {
            c->retire_data_path(0, "socket_error");
        }
        return;
    }
}

void engine::close()
{
    if (!std::exchange(open, false))
    {
        return;
    }
    const auto clear_output = [](const socket_binding& binding)
    {
        binding.output->packets.clear();
        binding.output->jumbo_slots = 0;
        binding.output->waiters.clear();
    };
    const auto close_binding = [&](const socket_binding& binding)
    {
        clear_output(binding);
        binding.close(binding.state.get());
    };
    if (draining_socket)
    {
        close_binding(*draining_socket);
        draining_socket.reset();
    }
    if (preferred_port)
    {
        close_binding(*preferred_port);
    }
    close_binding(port);
    if (alternate)
    {
        close_binding(*alternate);
        alternate.reset();
    }
    for (const auto& [id, binding] : path_sockets)
    {
        clear_output(binding);
    }
    events.notify();
    sent.notify();
    auto connections = std::move(routes);
    for (const auto& [id, weak] : connections)
    {
        if (auto c = weak.lock())
        {
            c->stop();
        }
    }
    terminal.clear();
    terminal_routes = 0;
    reset_routes.clear();
    pending.clear();
    handshakes.clear();
}

std::size_t socket_output::complete_application_prefix(std::size_t count)
{
    // sendmmsg returns an accepted prefix. Remove its matching awaiting-send entries in one
    // operation. Probes, displaced sends and encryption-level transitions retain individual callbacks.
    const auto& first = packets.front();
    if (count < 2 || !first.quic || first.quic->level != kind::application)
    {
        return 0;
    }
    auto c = first.connection.lock();
    if (!c || !c->open || c->send_generation != first.quic->generation)
    {
        return 0;
    }
    const auto id = first.path_id;
    auto& space = c->application_space(id);
    const auto available = std::min(count, space.awaiting_send.size());
    std::size_t n = 0;
    std::size_t bytes_sent = 0;
    for (; n < available; ++n)
    {
        const auto& packet = packets[n];
        const auto& q = packet.quic;
        if (!q || q->level != kind::application || !q->paced || q->purpose != packet_probe::none
            || q->generation != c->send_generation || packet.path_id != id || q->number != space.awaiting_send[n]
            || c.owner_before(packet.connection) || packet.connection.owner_before(c))
        {
            break;
        }
        bytes_sent += q->size;
    }
    if (n < 2)
    {
        return 0;
    }
    auto& recovery = c->recovery_for(id);
    bool wake = std::exchange(recovery.batch_blocked, false);
    if (!space.sent.empty() && space.largest_ack && space.awaiting_send.front() <= *space.largest_ack)
    {
        space.loss_at = std::min(space.loss_at, clock::now());
        wake = true;
    }
    space.awaiting_send.erase(
        space.awaiting_send.begin(),
        space.awaiting_send.begin() + static_cast<std::ptrdiff_t>(n)
    );
    recovery.queued_bytes -= bytes_sent;
    for (std::size_t i = 0; i < n; ++i)
    {
        auto& packet = packets.front();
        jumbo_slots -= packet.extra_slots;
        recycle(packet.data);
        packets.pop_front();
    }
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

void socket_output::protect_front()
{
    constexpr std::size_t max_headers = 64;
    std::array<std::array<std::byte, 16>, max_headers> samples{};
    const auto& key = packets.front().slice.header_key;
    std::size_t count = 0;
    for (const auto& packet : packets)
    {
        const auto& slice = packet.slice;
        if (slice.header_key != key || count == samples.size())
        {
            break;
        }
        std::ranges::copy(slice.bytes.subspan(slice.number_offset + 4).first<16>(), samples[count++].begin());
    }
    crypto::packet_cipher::masks(*key, std::span(samples).first(count));
    for (std::size_t i = 0; i < count; ++i)
    {
        auto& slice = packets[i].slice;
        const auto& mask = samples[i];
        slice.bytes[0] ^= mask[0] & std::byte{31};
        for (std::size_t j = 0; j < 4; ++j)
        {
            slice.bytes[slice.number_offset + j] ^= mask[1 + j];
        }
        slice.header_key.reset();
    }
}

void connection_state::flush_scheduled()
{
    if (log)
    {
        flush<true>();
        return;
    }
#if defined(__linux__)
    // Assemble the flight first. When this worker owns an idle native writer it can submit one
    // nonblocking batch here, after every packet has entered recovery. A busy socket keeps its writer.
    const auto& primary = primary_port();
    const auto mode = udp::batch_access::mode();
    if (owner->connection_count == 1 && primary.native_udp && !primary.output->writing
        && mode != udp::batch_mode::single)
    {
        const auto socket = primary; // A policy callback can replace the active path during flush.
        auto& output = *socket.output;
        output.writing = true;
        try
        {
            flush<false>();
            if (owner->open && !output.packets.empty() && protect_ready(*owner, output))
            {
                if (const auto count = send_batch(*owner, socket, mode))
                {
                    complete_sent(*owner, output, count);
                }
            }
        }
        catch (...)
        {
            fail(std::current_exception());
        }
        if (owner->open && !owner->io.stopped() && !output.packets.empty())
        {
            owner->io.spawn(send_packets(owner, socket));
        }
        else
        {
            output.writing = false;
        }
        return;
    }
#endif
    flush<false>();
}

send_slice socket_output::acquire_slice(std::size_t size)
{
    // Each socket can fill two blocks. Keep at most four per worker, so two stalled packets
    // on different sockets leave room for another socket's full two-block flight.
    static thread_local std::array<std::shared_ptr<send_slab>, 4> blocks;
    std::shared_ptr<send_slab>* spare = nullptr;
    std::size_t owned = 0;
    for (auto& block : blocks)
    {
        if (!block || block.use_count() == 1)
        {
            if (!spare)
            {
                spare = &block;
            }
        }
        else if (block->writer == this)
        {
            ++owned;
            if (size <= block->data.size() - block->used)
            {
                auto region = std::span(block->data).subspan(block->used, size);
                block->used += size;
                return {block, region};
            }
        }
    }
    if (!spare || owned == 2 || size > sizeof(send_slab::data))
    {
        return {};
    }
    if (!*spare)
    {
        *spare = std::make_shared_for_overwrite<send_slab>();
    }
    auto& block = **spare;
    block.writer = this;
    block.used = size;
    return {*spare, std::span(block.data).first(size)};
}

bool engine::send(
    udp::endpoint to,
    buffer data,
    const socket_binding* via,
    bool candidate_path,
    bool ect0,
    std::weak_ptr<connection_state> connection,
    std::uint32_t path_id,
    const udp::packet_info* source,
    bool path_mtu_limited,
    const std::optional<queued_packet>& quic,
    bool* filtered,
    send_slice slice
)
{
    const auto& socket = via ? *via : port;
    auto& output = *socket.output;
    const auto size = slice.slab ? slice.bytes.size() : data.size();
    if (!open || io.stopped() || !output.has_room(size))
    {
        return false;
    }
    if (socket.encode && !socket.encode(socket.state.get(), data))
    {
        if (filtered)
        {
            *filtered = true;
        }
        return false;
    }
    if (!open || !output.has_room(size))
    {
        return false;
    }
    const auto extra = socket_output::extra_slots(size);
    output.packets.push_back(
        {std::move(to),
         source && !source->local_address.empty() ? std::optional(*source) : std::nullopt,
         std::move(data),
         candidate_path,
         ect0,
         path_mtu_limited,
         std::move(connection),
         path_id,
         quic,
         extra,
         std::move(slice)}
    );
    output.jumbo_slots += extra;
    ++output.queued;
    if (!std::exchange(output.writing, true))
    {
        io.spawn(send_packets(shared_from_this(), socket));
    }
    return true;
}

void socket_output::available()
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

buffer engine::new_token(const udp::endpoint& peer, std::uint32_t version)
{
    auto bound = peer;
    bound.port = 0;
    auto contents = buffer_of(1);
    wire::append(contents, address_token(bound, version));
    wire::integer(contents, 8, seconds_now());
    return tls::detail::ticket_keys_access::seal(new_tokens, contents);
}

buffer engine::register_reset(bytes token, const std::shared_ptr<connection_state>& c)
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

bool engine::handle_reset(bytes token, const udp::endpoint& peer)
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
                    return !p.abandoned && p.validation.socket.state && same_endpoint(p.validation.peer, peer);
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

void engine::retain_terminal(const connection_state& c, buffer response)
{
    // Past the limit a closed connection keeps no state: its peer's later packets draw a stateless reset.
    if (!open || io.stopped() || terminal_routes >= terminal_limit)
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
    t->expires = clock::now() + 3 * c.pto(true, id);
    t->next_response = clock::now() + t->interval;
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
    try
    {
        for (const auto& id : ids)
        {
            terminal[id] = t;
        }
        t->timer = io.call_at(t->expires, [self = shared_from_this(), ids, t] { self->expire_terminal(ids, t); });
    }
    catch (...)
    {
        // No timer would ever remove the routes already entered.
        forget_terminal(ids, t);
        throw;
    }
    ++terminal_routes;
    if (!c.server() && t->socket.state != port.state)
    {
        draining_socket = t->socket;
    }
}

void engine::forget_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>& t)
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

void engine::expire_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>& t)
{
    if (open)
    {
        --terminal_routes;
    }
    if (draining_socket && draining_socket->state == t->socket.state)
    {
        draining_socket.reset();
        if (!holds(t->socket))
        {
            t->socket.close(t->socket.state.get());
        }
    }
    forget_terminal(ids, t);
}

void engine::stateless_reset(
    bytes id,
    std::size_t packet_size,
    const udp::endpoint& peer,
    const socket_binding& via,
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
void engine::receive(
    const socket_binding& ingress,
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
void engine::dispatch(
    const socket_binding& ingress,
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
            if (!t.response.empty() && clock::now() >= t.next_response && t.response.size() <= 3 * received
                && ingress.state == t.socket.state && same_endpoint(t.peer, peer))
            {
                send(
                    peer,
                    t.response,
                    &t.socket,
                    false,
                    false,
                    {},
                    0,
                    t.source.local_address.empty() ? nullptr : &t.source
                );
                t.next_response = clock::now() + t.interval;
                t.interval *= 2;
            }
            return;
        }
        if (!c && h.type == kind::application && packet.size() >= 21 && handle_reset(packet.last(16), peer))
        {
            return;
        }
        if (!c && config->mode == role::server)
        {
            // The preferred port accepts packets for an already issued CID only.
            if (preferred_port && ingress.state == preferred_port->state)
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
                send(peer, std::move(response), nullptr, false, false, {}, 0, arrival);
                return;
            }
            if (h.type == kind::application && packet.size() > 21)
            {
                stateless_reset(id, packet.size(), peer, port, arrival);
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
            std::optional<std::chrono::steady_clock::time_point> new_token_expires;
            if (!h.token.empty())
            {
                // A Retry token binds both CIDs and the full address. NEW_TOKEN binds the IP,
                // interface scope and version and permits the client's ephemeral port to change.
                // Each kind has its own key ring and lifetime: a Retry token returns within the handshake, a NEW_TOKEN
                // on a later connection.
                const auto retry_plain = tls::detail::ticket_keys_access::open(tokens, h.token);
                const auto plain =
                    retry_plain ? retry_plain : tls::detail::ticket_keys_access::open(new_tokens, h.token);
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
                        const auto now = seconds_now();
                        const auto lifetime = static_cast<std::uint64_t>(
                            (is_retry ? retry_token_lifetime : std::chrono::seconds(new_token_lifetime)).count()
                        );
                        if (issued <= now && now - issued <= lifetime)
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
                                new_token_expires =
                                    std::chrono::steady_clock::now() + std::chrono::seconds(lifetime - (now - issued));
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
            if (new_token_expires)
            {
                // A token is spent only by an Initial that authenticates, so damage in transit does not cost the
                // client its token. RFC 9000, Section 8.1.4: a NEW_TOKEN validates one handshake. A replayed one,
                // or one the full filter cannot remember, leaves the client unvalidated: the 3x anti-amplification
                // limit and the unvalidated share of the handshake table apply, and a Retry may follow.
                if (!authentic())
                {
                    return;
                }
                validated = tls::detail::ticket_keys_access::use_once(new_tokens, h.token, *new_token_expires);
            }
            auto source = handshake_source_of(peer);
            const auto admission = admit(source, validated);
            if (admission == admission::refuse)
            {
                refuse(h, peer, arrival);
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
                wire::append(response, tls::detail::ticket_keys_access::seal(tokens, contents));
                wire::append(response, wire::retry_tag(h.version, id, response));
                send(peer, std::move(response), nullptr, false, false, {}, 0, arrival);
                return;
            }
            if (!new_token_expires && !authentic())
            {
                return;
            }
            c = std::make_shared<connection_state>(shared_from_this());
            c->peer = peer;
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
                const auto now = clock::now();
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(never - now);
                c->handshake_deadline = *timeout >= remaining ? never : now + *timeout;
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
                stateless_reset(id, packet.size(), peer, ingress, arrival);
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

engine::admission engine::admit(const std::string& source, bool validated)
{
    const auto closed = [](const auto& c) { return !c->open; };
    std::erase_if(handshakes, closed);
    std::erase_if(pending, closed);
    if (!validated)
    {
        const auto unvalidated = std::ranges::count_if(handshakes, [](const auto& c) { return !c->address_valid; });
        return std::cmp_less(unvalidated, unvalidated_limit) && handshakes.size() < handshake_limit
                       && pending.size() < backlog_limit
                   ? admission::start
                   : admission::retry;
    }
    if (pending.size() >= backlog_limit)
    {
        return admission::refuse;
    }
    if (handshakes.size() < handshake_limit)
    {
        return admission::start;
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

void engine::refuse(const wire::header& h, const udp::endpoint& peer, const udp::packet_info* arrival)
{
    // A stateless Initial with CONNECTION_CLOSE(CONNECTION_REFUSED) (RFC 9000, Section 5.2.2) lets a client fail at
    // once instead of retrying until its handshake times out. It is smaller than the 1200-byte datagram it answers.
    auto header = wire::prefix(kind::initial, h.version, h.source, cid());
    header.front() |= std::byte{3};
    const auto payload = control({0x1c, 2, 0, 0});
    wire::varint(header, 0); // token
    wire::varint(header, 4 + payload.size() + 16);
    wire::integer(header, 4, 0);
    auto keys = wire::protection::initial(h.version, h.destination, true, crypto::direction::encrypt);
    send(peer, keys.seal(std::move(header), payload, 0), nullptr, false, false, {}, 0, arrival);
}

void engine::handshake_complete(const std::shared_ptr<connection_state>& c)
{
    const auto it = std::ranges::find(handshakes, c);
    if (it == handshakes.end())
    {
        return;
    }
    handshakes.erase(it);
    pending.push_back(c);
    events.notify();
}

connection_state::connection_state(std::shared_ptr<engine> socket)
    : owner(std::move(socket))
    , path(owner->policies.path())
    , events(owner->io)
    , incoming_stream(owner->io)
{
    ++owner->connection_count;
}

connection_state::~connection_state()
{
    --owner->connection_count;
    clear_output_waiter();
    finish_log("local", "aborted");
    timer.cancel();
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
    // The reason this connection failed says more than that its engine has closed since.
    if (io_context::current() == &owner->io && failure)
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
    finish_log("local", "aborted");
    timer.cancel();
    incoming_stream.notify();
    events.notify();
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

void connection_state::close(std::uint64_t code, bool application)
{
    if (!open)
    {
        return;
    }
    if (tls && owner->open && !owner->io.stopped())
    {
        auto level = key(kind::application).tx ? kind::application
                     : key(kind::handshake).tx ? kind::handshake
                                               : kind::initial;
        auto payload = application && level == kind::application ? control({0x1d, code, 0})
                                                                 : control({0x1c, application ? 12 : code, 0, 0});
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
    finish_log("local", application ? "application" : "error", code, application);
    drain();
}

void connection_state::fail(const std::exception_ptr& exception)
{
    failure = exception;
    std::uint64_t code = 1;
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
    catch (const std::exception& e)
    {
        failure = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::protocol_error), e.what()));
    }
    try
    {
        close(code, false);
    }
    catch (...)
    {
        stop();
    }
}

// The engine tests call these from another translation unit; an optimised build inlines the implicit instantiation
// away.
template void engine::receive<
    false>(const socket_binding&, const udp::endpoint&, bytes, unsigned, const udp::packet_info*);
template void engine::receive<
    true>(const socket_binding&, const udp::endpoint&, bytes, unsigned, const udp::packet_info*);
} // namespace pace::quic::detail
