#include "quic/transport/state.hpp"

#include <iterator>
#include <limits>

namespace pace::quic::detail
{
bool same(bytes a, bytes b)
{
    return std::ranges::equal(a, b);
}

namespace
{
struct packet_layout
{
    std::size_t prefix, token, body, protected_size, length;

    std::size_t size() const
    {
        return prefix + length + protected_size;
    }
};

packet_layout layout(kind level, std::size_t dcid, std::size_t scid, std::size_t token, std::size_t body, bool pad)
{
    const auto token_size = level == kind::initial ? wire::varint_width(token) + token : 0;
    const auto prefix = dcid + (level == kind::application ? 1 : 7 + scid) + token_size;
    constexpr std::size_t protection = 4 + 16; // Packet number and AEAD tag.
    if (pad && prefix + 2 + protection < base_mtu)
    {
        body = std::max(body, base_mtu - prefix - 2 - protection);
    }
    const auto protected_size = protection + body;
    return {
        prefix,
        token_size,
        body,
        protected_size,
        level == kind::application ? 0U : wire::varint_width(protected_size)
    };
}
} // namespace

std::size_t connection_state::pending_packet_size(kind level, const item& content) const
{
    const auto cid_size = level == kind::application && responding_to_migration()
                              ? peer_ids.at(candidate->cid).id.size()
                              : destination.size();
    const auto size =
        layout(level, cid_size, source.size(), token.size(), content->frame_size(), level == kind::initial).size();
    // STREAM data is split to the path MTU before admission.
    return level == kind::application ? std::min(size, content->unreliable ? send_mtu(0) : packetization_mtu(0)) : size;
}

std::size_t connection_state::initial_payload_limit() const
{
    const auto header =
        layout(kind::initial, destination.size(), source.size(), token.size(), base_mtu, false).size() - base_mtu;
    return base_mtu - std::min(base_mtu, header);
}

void connection_state::fit_initial_frame(packet_space& s, const item& content)
{
    if (content->data.front() != std::byte{6} || pending_packet_size(kind::initial, content) <= base_mtu)
    {
        return;
    }
    wire::reader frame{bytes(content->data).subspan(1)};
    const auto offset = frame.varint();
    const auto data = frame.vector();
    const auto limit = initial_payload_limit();
    const auto offset_size = 1 + wire::varint_width(offset);
    if (offset_size + 1 >= limit)
    {
        throw wire::error(0x10, "QUIC Initial token leaves no room for CRYPTO data");
    }
    const auto room = limit - offset_size;
    auto length = room - wire::varint_width(room);
    // A fragment at the varint boundary may have room for one more byte.
    length += length + 1 + wire::varint_width(length + 1) <= room;

    auto first = control({6, offset});
    wire::vector(first, data.first(length));
    auto rest = control({6, offset + length});
    wire::vector(rest, data.subspan(length));
    s.pending.insert(
        std::next(s.pending.begin()),
        std::make_shared<transmission>(transmission{.data = std::move(rest)})
    );
    content->data = std::move(first);
}

template <bool tracing>
bool connection_state::send_on(
    std::uint32_t id,
    bytes payload,
    item content,
    packet_probe purpose,
    std::optional<std::uint32_t> ack_path
)
{
    if (!id)
    {
        return send_packet<
            tracing>(kind::application, payload, std::move(content), nullptr, {}, purpose, never, ack_path);
    }
    // An abandoned path has released its peer CIDs and a validating one may not hold any yet; a stale selected
    // path can name either.
    if (!usable(id))
    {
        return false;
    }
    const auto route = route_for(id);
    return send_packet<tracing>(
        kind::application,
        payload,
        std::move(content),
        &route,
        paths.at(id).peer_ids.begin()->second.id,
        purpose,
        never,
        ack_path
    );
}

template bool connection_state::send_on<true>(std::uint32_t, bytes, item, packet_probe, std::optional<std::uint32_t>);
template bool connection_state::send_on<false>(std::uint32_t, bytes, item, packet_probe, std::optional<std::uint32_t>);

template <bool tracing>
bool connection_state::send_packet(
    kind level,
    bytes payload,
    item content,
    const path_view* probe,
    bytes probe_cid,
    packet_probe purpose,
    stamp pacing_time,
    std::optional<std::uint32_t> ack_path
)
{
    std::optional<path_view> surviving;
    if (level == kind::application && !probe && zero_abandoned)
    {
        if (!usable(selected_path))
        {
            return false;
        }
        surviving.emplace(route_for(selected_path));
        probe = &*surviving;
        probe_cid = paths.at(selected_path).peer_ids.begin()->second.id;
    }
    const auto path_id = probe ? probe->path_id : 0;
    auto& s = path_id ? paths.at(path_id).packets : space(level);
    auto& tx = key(level).tx;
    if (!tx)
    {
        return false;
    }
    if (!closing && send_retry_at != never && send_retry_at > clock::now())
    {
        return false;
    }
    if (s.next > wire::maximum)
    {
        throw wire::error(0xf, "exhausted QUIC packet numbers");
    }
    // RFC 9001, Section 6.6: AES-GCM may protect 2^23 packets with one key. Update keys from 2^21 packets on, so an
    // acknowledgement in the current phase, which a key update requires, has 2^21 packets to arrive. A peer that
    // never acknowledges one gets the connection closed with AEAD_LIMIT_REACHED at 2^22, before the limit is at
    // risk; the close itself is the only packet sent after that.
    if (level == kind::application && !closing)
    {
        constexpr std::uint64_t update_after = std::uint64_t{1} << 21;
        constexpr std::uint64_t packet_limit = std::uint64_t{1} << 22;
        if (tx_generation_count >= update_after && confirmed && phase_acked)
        {
            change_keys();
        }
        if (tx_generation_count >= packet_limit)
        {
            throw wire::error(0xf, "QUIC AEAD confidentiality limit reached");
        }
    }
    // Once a fresh non-probing packet announces a move, even HANDSHAKE_DONE
    // and ACKs must reach the new address. Charge them to that path's credit.
    std::optional<path_view> responding;
    if (!probe && level == kind::application && responding_to_migration())
    {
        responding.emplace(
            path_view{
                candidate->socket,
                candidate->peer,
                0,
                0,
                candidate->source.local_address.empty() ? nullptr : &candidate->source
            }
        );
        probe = &*responding;
        probe_cid = peer_ids.at(candidate->cid).id;
    }
    const auto& socket = probe ? probe->socket : primary_port();
    auto& r = recovery_for(path_id);
    const auto destination_id = probe ? probe_cid : bytes(destination);
    const auto packet_size = [&](std::size_t body)
    {
        return layout(
            level,
            destination_id.size(),
            source.size(),
            token.size(),
            body,
            level == kind::initial && (!server() || content)
        );
    };

    const auto gather = content && payload.empty() && !content->parts.empty();
    const auto payload_size = gather ? content->frame_size() : payload.size();
    buffer piggybacked_ack;
    if (content && (level == kind::initial || level == kind::handshake) && !s.received.empty())
    {
        // Repeat the current ACK with handshake data. Losing an ACK-only datagram
        // must not deprive a peer that received our TLS flight of an RTT sample.
        auto ack = s.ack_frame(clock::now());
        const auto with_ack = packet_size(payload_size + ack.size()).size();
        if (with_ack <= base_mtu && (!server() || address_valid || sent_bytes + with_ack <= 3 * received_bytes))
        {
            piggybacked_ack = std::move(ack);
        }
    }
    else if (
        content && !content->unreliable && level == kind::application && !probe && s.ack_at != never
        && !s.received.empty()
    )
    {
        // Carry a pending 1-RTT ACK on outgoing data rather than in a datagram of its own. A DATAGRAM
        // frame without a length runs to the end of the packet, so it never carries one.
        auto ack = s.ack_frame(clock::now(), multipath() ? std::optional<std::uint32_t>(0) : std::nullopt);
        if (packet_size(payload_size + ack.size()).size() <= send_mtu(0))
        {
            piggybacked_ack = std::move(ack);
        }
    }
    const bool paced = level == kind::application && (content || purpose == packet_probe::mtu);
    const auto& binding = controller_for(path_id);
    const auto burst = socket.native_udp && pacing_time != never
                           ? pacing_batch(binding.rate(binding.controller), r.delivered, send_mtu(path_id))
                           : pacing_burst;
    // One eligible jumbo datagram may exceed the earned batch budget. Charge its full pacing interval.
    const auto available =
        !r.queued_bytes ? std::max(burst, send_mtu(path_id)) : burst - std::min(burst, r.queued_bytes);
    auto payload_limit = std::numeric_limits<std::uint64_t>::max();
    if (content && purpose != packet_probe::pto)
    {
        const auto window = binding.window(binding.controller);
        payload_limit = window - std::min(window, r.in_flight());
    }
    auto plan = packet_size(payload_size + piggybacked_ack.size());
    if (!piggybacked_ack.empty() && (plan.size() > payload_limit || (paced && plan.size() > available)))
    {
        piggybacked_ack.clear();
        plan = packet_size(payload_size);
    }
    const bool includes_ack = !piggybacked_ack.empty();
    const auto size = plan.size();
    if (!closing && !socket.output->has_room(size))
    {
        if (purpose != packet_probe::validation && r.output_blocked != socket.output)
        {
            clear_output_waiter(path_id);
            socket.output->waiters.emplace(std::pair{this, path_id}, weak_from_this());
            r.output_blocked = socket.output;
        }
        return false;
    }
    if (level == kind::initial && size > base_mtu)
    {
        throw wire::error(0x10, "QUIC Initial exceeds the UDP payload limit");
    }
    if (size > payload_limit)
    {
        return false;
    }
    // PMTU discovery checks its window and deadline before building a probe and charges its full pacing interval.
    if (paced && purpose != packet_probe::mtu && size > available)
    {
        r.batch_blocked = true;
        return false;
    }
    if (server() && !address_valid && sent_bytes + size > 3 * received_bytes)
    {
        return false;
    }
    const bool on_candidate = probe && !path_id && candidate && candidate->matches(*probe);
    if (on_candidate && !candidate->initiated && !candidate->reachable
        && size > 3 * candidate->received - candidate->sent)
    {
        return false;
    }
    if (responding && candidate->sent + size > 10 * base_mtu)
    {
        return false;
    }
    std::byte flags{};
    if (level == kind::application && sent_phase)
    {
        flags |= std::byte{4};
    }
    if (remote.grease && (level == kind::application || level == kind::handshake))
    {
        // Use one independently generated bit per packet without a provider call for every header.
        if (!fixed_bit_remaining)
        {
            crypto::random_bytes(std::as_writable_bytes(std::span(fixed_bit_random)));
            fixed_bit_remaining = static_cast<unsigned>(fixed_bit_random.size()) * 8;
        }
        const auto bit = --fixed_bit_remaining;
        flags ^= static_cast<std::byte>(((fixed_bit_random[bit / 8] >> (bit % 8)) & 1) << 6);
    }
    const auto pn = s.next++;
    buffer packet;
    buffer traced_body;
    send_slice slice;
    if (!tracing && pacing_time != never && level == kind::application && socket.native_udp && !socket.encode && !probe
        && !closing && size <= ethernet_payload)
    {
        slice = socket.output->acquire_slice(size);
    }
    if (slice.slab)
    {
        slice.number_offset = 1 + destination_id.size();
        if (gather || includes_ack)
        {
            // Pack the entire plaintext into its final slab slice. Control frames and their accompanying
            // ACK then join the same header-protection and UDP batch as neighboring STREAM packets.
            auto body = slice.bytes.subspan(slice.number_offset + 4, plan.body);
            auto out = body.begin();
            if (gather)
            {
                for (const auto& part : content->parts)
                {
                    out = std::ranges::copy(part->data, out).out;
                }
            }
            else
            {
                out = std::ranges::copy(payload, out).out;
            }
            out = std::ranges::copy(piggybacked_ack, out).out;
            std::fill(out, body.end(), std::byte{});
            slice.header_key = tx->seal_short_payload(slice.bytes, destination_id, flags, pn, body);
        }
        else
        {
            slice.header_key = tx->seal_short_payload(slice.bytes, destination_id, flags, pn, payload);
        }
    }
    else
    {
        packet = wire::prefix(
            level,
            level == kind::early ? chosen : version,
            destination_id,
            source,
            plan.token + plan.length + plan.protected_size,
            socket.output->take_buffer(size)
        );
        packet.front() = (packet.front() | std::byte{3}) ^ flags;
        if (level == kind::initial)
        {
            wire::vector(packet, token);
        }
        if (plan.length)
        {
            wire::varint(packet, plan.protected_size);
        }
        wire::integer(packet, 4, pn);
        const auto header_size = packet.size();
        if (gather)
        {
            for (const auto& part : content->parts)
            {
                wire::append(packet, part->data);
            }
        }
        else
        {
            wire::append(packet, payload);
        }
        wire::append(packet, piggybacked_ack);
        packet.resize(size); // Append Initial padding and the tag slot.
        if constexpr (tracing)
        {
            if (log)
            {
                const auto body = bytes(packet).subspan(header_size, plan.body);
                traced_body.assign(body.begin(), body.end());
            }
        }
        tx->seal(packet, header_size, pn, path_id);
    }
    if (level == kind::application)
    {
        ++tx_generation_count;
    }
    if (closing)
    {
        close_packet = packet;
    }
    auto target = probe ? probe->peer : peer;
    const auto* source = probe ? probe->source : primary_source(socket);
    std::optional<std::size_t> tuple;
    if constexpr (tracing)
    {
        if (log)
        {
            tuple = log->assign_tuple(socket.local(socket.state.get()), target);
            if (!on_candidate)
            {
                r.qlog_tuple = tuple;
            }
        }
    }
    const bool marking = level == kind::application && content && !on_candidate && (!probe || usable(path_id))
                         && purpose == packet_probe::none && mark_ecn(path_id, socket);
    const auto route_id = on_candidate ? candidate->id : active_route_id;
    const queued_packet metadata{
        level,
        pn,
        send_generation,
        route_id,
        size,
        includes_ack ? std::optional<std::uint32_t>(0) : ack_path,
        purpose,
        paced,
        on_candidate,
        (content && purpose != packet_probe::pto) || purpose == packet_probe::mtu
    };
    bool filtered = false;
    const bool accepted = owner->send(
        std::move(target),
        std::move(packet),
        &socket,
        on_candidate || path_id,
        marking,
        weak_from_this(),
        path_id,
        source,
        level == kind::application && purpose != packet_probe::mtu && !on_candidate && socket.can_probe_mtu,
        closing ? std::nullopt : std::optional(metadata),
        &filtered,
        std::move(slice)
    );
    if (accepted && !closing)
    {
        s.awaiting_send.push_back(pn);
    }
    if (accepted && closing)
    {
        close_output = socket.output;
        close_sequence = socket.output->queued;
    }
    if (!accepted)
    {
        s.skip(pn);
    }
    if (!accepted && !filtered)
    {
        send_retry_at = clock::now() + micros(1000);
        if constexpr (tracing)
        {
            if (log)
            {
                log->packet("packet_dropped", level, pn, size, {}, "internal_error", tuple, false, path_id);
            }
        }
        return false;
    }
    // A caller's packet transform may deliberately discard a packet to simulate transit loss.
    // It has no queue slot, and an ACK it carried still needs to go out.
    if (filtered && (!content || purpose == packet_probe::mtu))
    {
        send_retry_at = clock::now() + micros(1000);
        return false;
    }
    ++r.traffic.packets_sent;
    r.traffic.bytes_sent += size;
    sent_bytes += size;
    if (on_candidate)
    {
        candidate->sent += size;
    }
    if (paced && accepted)
    {
        r.queued_bytes += size;
    }
    if (includes_ack && accepted)
    {
        s.ack_at = never;
        s.eliciting = 0;
    }
    const bool marked = accepted && marking;
    if (marked)
    {
        sent_marked(path_id);
    }
    if constexpr (tracing)
    {
        if (log)
        {
            if (accepted)
            {
                log->packet(
                    "packet_sent",
                    level,
                    pn,
                    size,
                    traced_body,
                    {},
                    tuple,
                    purpose == packet_probe::mtu,
                    path_id
                );
            }
            else
            {
                log->packet("packet_dropped", level, pn, size, {}, "internal_error", tuple, false, path_id);
            }
        }
    }
    if (purpose == packet_probe::mtu || (path_id && !content))
    {
        return true;
    }
    if (content)
    {
        const auto now = clock::now();
        if (idle_restart)
        {
            idle_since = now;
            idle_restart = false;
        }
        content->latest_packet = pn;
        for (const auto& part : content->parts)
        {
            part->latest_packet = pn;
        }
        auto& inserted = s.sent[pn];
        inserted = sent_packet{
            std::move(content),
            now,
            size,
            r.delivered,
            r.flight ? r.last_delivery : now,
            r.flight ? r.last_delivery_sent : now,
            space(level).pending.size() <= 1,
            sent_phase,
            tracing ? level : kind::initial,
            on_candidate || r.minimum == micros::max() ? 0 : r.history.sent(now),
            route_id,
            marked,
            filtered
        };
        r.flight += size;
        s.last_sent = now;
        if (!on_candidate)
        {
            binding.sent(binding.controller, cc::sample{now, now, size, r.flight});
        }
        if constexpr (tracing)
        {
            if (log)
            {
                log->metrics(*this, path_id);
            }
        }
        const auto rate = std::max<std::uint64_t>(1, binding.rate(binding.controller));
        const auto interval = pacing_interval(size, rate);
        inserted.pacing_charge = interval;
        if (pacing_time != never)
        {
            r.next_send = pace_packet(r.next_send, pacing_time, size, rate, burst);
        }
        else
        {
            r.next_send = std::max(r.next_send, now - std::chrono::nanoseconds(2 * base_mtu * nanos_per_second / rate))
                          + interval;
        }
    }
    return true;
}

void connection_state::change_keys(bool peer_update)
{
    if ((!confirmed && !peer_update) || !phase_acked)
    {
        throw std::logic_error("QUIC key update requires confirmation and an ACK in this phase");
    }
    auto suite = handshake_engine().cipher_suite();
    auto secret = wire::update_secret(version, suite, tx_secret);
    key(kind::application)
        .tx.emplace(
            version,
            suite,
            crypto::direction::encrypt,
            secret,
            handshake_engine().traffic_secret(tls::encryption_level::application, crypto::direction::encrypt)
        );
    crypto::erase(tx_secret);
    tx_secret = std::move(secret);
    sent_phase = !sent_phase;
    if (log)
    {
        log->key(kind::application, server(), peer_update ? "remote_update" : "local_update");
    }
    phase_acked = false;
    tx_generation_count = 0;
}

template <bool tracing>
void connection_state::receive(const wire::header& h, bytes packet, path_view route)
{
    auto dropped = [&](std::string_view reason)
    {
        if constexpr (tracing)
        {
            if (log)
            {
                log->unauthenticated_drop(
                    h.type,
                    packet.size(),
                    reason,
                    log->known_tuple(route.socket.local(route.socket.state.get()), route.peer),
                    route.path_id
                );
            }
        }
    };
    if (!local.grease && (as_uint(packet.front()) & 0x40) == 0)
    {
        dropped("invalid");
        return;
    }
    if (h.type == kind::retry)
    {
        if (server() || authenticated_packet || !retry_id.empty() || h.version != version
            || !same(h.destination, source) || same(h.source, destination)
            || !wire::valid_retry(version, original, packet))
        {
            dropped("invalid");
            return;
        }
        if constexpr (tracing)
        {
            if (log)
            {
                log->packet(
                    "packet_received",
                    h.type,
                    {},
                    packet.size(),
                    {},
                    {},
                    log->assign_tuple(route.socket.local(route.socket.state.get()), route.peer)
                );
            }
        }
        ++send_generation;
        pending_pto.reset();
        initial_size_rejections = 0;
        retry_id.assign(h.source.begin(), h.source.end());
        destination = retry_id;
        token.assign(h.token.begin(), h.token.end());
        // Retry changes the destination CID for both Initial and 0-RTT packets. Preserve
        // packet numbers and retransmit their contents in original send order.
        for (auto level : {kind::initial, kind::early})
        {
            auto& s = space(level);
            for (const auto number : s.awaiting_send)
            {
                s.skip(number);
            }
            s.awaiting_send.clear();
            for (auto it = s.sent.rbegin(); it != s.sent.rend(); ++it)
            {
                const auto& p = it->second;
                flight -= p.size;
                if (!p.content->queued)
                {
                    p.content->queued = true;
                    s.pending.push_front(p.content);
                }
            }
            s.sent.clear();
        }
        backoff = 0;
        next_send = {};
        initial_keys(destination);
        schedule();
        return;
    }
    if (h.type == kind::negotiation)
    {
        if (server() || authenticated_packet || negotiated_retry || !retry_id.empty() || !same(h.source, original)
            || !same(h.destination, source) || h.token.empty() || h.token.size() % 4)
        {
            dropped("invalid");
            return;
        }
        wire::reader versions{h.token};
        std::set<std::uint32_t> offered;
        while (!versions.rest.empty())
        {
            offered.insert(static_cast<std::uint32_t>(versions.integer(4)));
        }
        if (offered.contains(chosen))
        {
            dropped("invalid");
            return;
        }
        auto choice =
            std::find_if(local.versions.begin(), local.versions.end(), [&](auto v) { return offered.contains(v); });
        if (choice == local.versions.end())
        {
            throw wire::error(0x11, "no supported QUIC version");
        }
        if constexpr (tracing)
        {
            if (log)
            {
                log->packet(
                    "packet_received",
                    h.type,
                    {},
                    packet.size(),
                    {},
                    {},
                    log->assign_tuple(route.socket.local(route.socket.state.get()), route.peer)
                );
            }
        }
        if constexpr (tracing)
        {
            finish_log("remote", "version_mismatch");
        }
        negotiated_retry = *choice;
        owner->routes.erase(source);
        local_ids.clear();
        id_announcements.clear();
        tls.reset();
        send_space_generation = ++send_generation;
        pending_pto.reset();
        initial_size_rejections = 0;
        spaces = {};
        for (auto& level : keys)
        {
            level.rx.reset();
            level.tx.reset();
            level.offset = 0;
            level.fragments.clear();
            level.fragments.next = 0;
            level.messages.clear();
        }
        flight = 0;
        backoff = 0;
        early_sent = false;
        early_stream_count = 0;
        streams.clear();
        opened = {};
        total_sent = 0;
        buffered_send = 0;
        sent_bytes = 0;
        next_send = {};
        start(peer_name);
        schedule();
        return;
    }
    if (h.type == kind::unknown)
    {
        dropped("unsupported");
        return;
    }
    const bool compatible = !server() && !version_locked && h.type == kind::initial && h.version != version
                            && std::ranges::find(local.versions, h.version) != local.versions.end();
    const bool original_initial = server() && original_rx && h.type == kind::initial && h.version == chosen;
    if (h.type != kind::application && h.version != (h.type == kind::early ? chosen : version) && !compatible
        && !original_initial)
    {
        dropped("unsupported");
        return;
    }
    auto& epoch = key(h.type);
    if (!epoch.rx)
    {
        dropped("keys_unavailable");
        return;
    }
    auto& s = route.path_id ? paths.at(route.path_id).packets : space(h.type);
    std::optional<wire::plaintext> plain;
    if (original_initial && original_rx)
    {
        plain = original_rx->open(packet, h.number_offset, s.expected(), route.path_id);
    }
    else if (compatible)
    {
        auto candidate = wire::protection::initial(
            h.version,
            retry_id.empty() ? bytes(original) : bytes(retry_id),
            true,
            crypto::direction::decrypt
        );
        plain = candidate.open(packet, h.number_offset, s.expected(), route.path_id);
        if (plain)
        {
            version = h.version;
            version_locked = true;
            initial_keys(retry_id.empty() ? bytes(original) : bytes(retry_id));
        }
    }
    else
    {
        plain = epoch.rx->open(packet, h.number_offset, s.expected(), route.path_id);
    }
    if (plain && h.type == kind::application)
    {
        // The first packet seen in an epoch need not be the first one sent. A reordered
        // packet only violates the boundary if its number overlaps an authenticated older epoch.
        if (((plain->flags & 4) != 0) != received_phase || plain->number < s.rx_phase_floor)
        {
            throw wire::error(0xe, "inconsistent authenticated QUIC key phase");
        }
        s.rx_phase_start = std::min(s.rx_phase_start, plain->number);
    }
    // A server confirms the handshake when it completes, so it may update its keys before
    // its HANDSHAKE_DONE reaches the client (RFC 9001, Section 6.1). Follow such an update.
    if (!plain && h.type == kind::application && (confirmed || connected))
    {
        if (previous_rx && clock::now() < previous_expiry)
        {
            plain = previous_rx->open(packet, h.number_offset, s.expected(), route.path_id);
            if (plain && (plain->number >= s.rx_phase_start || ((plain->flags & 4) != 0) == received_phase))
            {
                throw wire::error(0xe, "invalid previous QUIC key phase");
            }
            if (plain)
            {
                s.rx_phase_floor = std::max(s.rx_phase_floor, plain->number + 1);
            }
        }
        else
        {
            previous_rx.reset();
        }
        if (!plain)
        {
            if (!next_rx)
            {
                const auto suite = handshake_engine().cipher_suite();
                next_secret = wire::update_secret(version, suite, rx_secret);
                next_rx.emplace(
                    version,
                    suite,
                    crypto::direction::decrypt,
                    next_secret,
                    handshake_engine().traffic_secret(tls::encryption_level::application, crypto::direction::decrypt)
                );
            }
            auto& next = *next_rx;
            plain = next.open(packet, h.number_offset, s.expected(), route.path_id);
            if (plain)
            {
                if (plain->number < s.expected() || ((plain->flags & 4) != 0) == received_phase)
                {
                    throw wire::error(0xe, "invalid QUIC key update");
                }
                previous_rx.emplace(std::move(epoch.rx.value()));
                previous_expiry = clock::now() + 3 * pto(true);
                epoch.rx.emplace(std::move(next));
                next_rx.reset();
                crypto::erase(rx_secret);
                rx_secret = std::move(next_secret);
                received_phase = !received_phase;
                if constexpr (tracing)
                {
                    if (log)
                    {
                        log->key(kind::application, !server(), "remote_update");
                    }
                }
                auto boundary = [](packet_space& space)
                {
                    space.rx_phase_floor = space.expected();
                    space.rx_phase_start = wire::maximum + 1;
                };
                boundary(spaces[2]);
                for (auto& [id, p] : paths)
                {
                    boundary(p.packets);
                }
                s.rx_phase_start = plain->number;
                s.rx_phase_floor = s.expected();
                if (sent_phase != received_phase)
                {
                    // A peer update also advances the sending keys before acknowledging its new phase.
                    phase_acked = true;
                    change_keys(true);
                }
            }
        }
    }
    if (!plain)
    {
        dropped("decryption_failure");
        if (++authentication_failures >= (std::uint64_t{1} << 36))
        {
            throw wire::error(0xf, "QUIC AEAD integrity limit reached");
        }
        if (h.type == kind::application && packet.size() >= 21)
        {
            owner->handle_reset(packet.last(16), route.peer);
        }
        return;
    }
    if (h.type == kind::initial)
    {
        if (!server() && !h.token.empty())
        {
            dropped("invalid");
            return;
        }
        if (!authenticated_packet && !server())
        {
            first_peer.assign(h.source.begin(), h.source.end());
            destination = first_peer;
        }
        else if (!same(h.source, first_peer))
        {
            dropped("invalid");
            return;
        }
    }
    if (h.type == kind::handshake && !same(h.source, first_peer))
    {
        dropped("invalid");
        return;
    }
    auto& r = recovery_for(route.path_id);
    ++r.traffic.packets_received;
    r.traffic.bytes_received += packet.size();
    if constexpr (tracing)
    {
        if (log && !r.qlog_tuple)
        {
            // A first authenticated packet on a path can close the connection before validation starts.
            r.qlog_tuple = log->assign_tuple(route.socket.local(route.socket.state.get()), route.peer);
        }
    }
    authenticated_packet = true;
    if (h.type == kind::handshake && server())
    {
        address_valid = true;
        original_rx.reset();
        if (key(kind::initial).rx)
        {
            discard(kind::initial);
        }
    }
    packet_destination.assign(h.destination.begin(), h.destination.end());
    frames<tracing>(h.type, std::move(*plain), packet.size(), route);
    if (confirmed && server() && h.type == kind::handshake)
    {
        discard(kind::handshake);
    }
    // With only a delayed ACK on an established path there is no flight to assemble.
    // Arm the same recovery deadlines now. A write from the awakened stream queues its own flush.
    const auto& app = space(kind::application);
    if (!tracing && !queued && open && confirmed && !closing && !candidate && paths.empty() && !zero_abandoned
        && !key(kind::initial).tx && !key(kind::handshake).tx && !pending_pto
        && pmtu.state == mtu_discovery::phase::complete && pmtu.due == never && !output_blocked
        && send_retry_at == never && app.pending.empty() && app.ack_at > clock::now())
    {
        refresh();
    }
    else
    {
        schedule();
    }
    if (!incoming.empty())
    {
        incoming_stream.notify();
    }
    events.notify();
}

template <bool tracing>
void connection_state::frames(kind level, wire::plaintext plain, std::size_t packet_size, path_view route)
{
    if (plain.payload.empty())
    {
        throw wire::error(10, "empty authenticated QUIC packet");
    }
    auto& s = route.path_id ? paths.at(route.path_id).packets : space(level);
    auto now = clock::now();
    auto expected = s.expected();
    if (level == kind::application && !route.path_id && !active(route))
    {
        // Check freshness before assigning amplification credit, and admit a new
        // tuple before adding its packet number to outgoing ACK ranges.
        const auto after = s.received.upper_bound(plain.number);
        const bool seen =
            plain.number < s.floor || (after != s.received.begin() && std::prev(after)->second >= plain.number);
        if (!seen && !observe(route, packet_size, plain))
        {
            return;
        }
    }
    if (!s.remember(plain.number, now, route.ecn))
    {
        if constexpr (tracing)
        {
            if (log)
            {
                // A replayed packet can come from any address: it assigns no tuple.
                log->packet(
                    "packet_dropped",
                    level,
                    plain.number,
                    packet_size,
                    {},
                    "duplicate",
                    log->known_tuple(route.socket.local(route.socket.state.get()), route.peer),
                    false,
                    route.path_id
                );
            }
        }
        return;
    }
    if constexpr (tracing)
    {
        if (log)
        {
            log->packet(
                "packet_received",
                level,
                plain.number,
                packet_size,
                plain.payload,
                {},
                log->assign_tuple(route.socket.local(route.socket.state.get()), route.peer),
                false,
                route.path_id
            );
        }
    }
    // Only a packet processed successfully restarts the idle timer (RFC 9000, Section 10.1):
    // not a duplicate, nor one from a tuple that was not admitted.
    idle_since = now;
    idle_restart = true;
    if (route.path_id)
    {
        observe_extra(route, packet_size);
    }
    wire::reader reader{plain.payload};
    bool eliciting = false;
    bool nonprobing = false;
    bool initial_probe = false;
    // Answer only the last PATH_CHALLENGE of a packet. Each answer is a padded datagram, so answering every frame
    // let one packet of 130 challenges draw 130 full-size datagrams. A peer repeats a challenge left unanswered.
    std::optional<wire::frame> challenge;
    while (!reader.rest.empty() && open)
    {
        auto frame = wire::read_frame(reader, level);
        if (wire::multipath_frame(frame.type))
        {
            if (!multipath())
            {
                throw wire::error(10, "multipath frame without negotiation");
            }
            if (frame.type != wire::max_path_id && frame.path_id > local_path_limit)
            {
                throw wire::error(10, "path exceeds advertised limit");
            }
            if (!frame.path_id && zero_abandoned && frame.type != wire::max_path_id
                && frame.type != wire::paths_blocked)
            {
                eliciting |= frame.type != wire::path_ack && frame.type != wire::path_ack_ecn;
                continue;
            }
            if (!frame.path_id && (frame.type == wire::path_new_cid || frame.type == wire::path_retire_cid))
            {
                frame.type = frame.type == wire::path_new_cid ? 0x18 : 0x19;
            }
            if (frame.type == wire::path_ack || frame.type == wire::path_ack_ecn)
            {
                if (frame.path_id)
                {
                    auto id = static_cast<std::uint32_t>(frame.path_id);
                    auto it = paths.find(id);
                    if (it == paths.end())
                    {
                        throw wire::error(10, "PATH_ACK for unknown path");
                    }
                    if (!it->second.abandoned)
                    {
                        ack<tracing>(level, frame, route.path_id == id, id);
                    }
                    continue;
                }
                frame.type = frame.type == wire::path_ack ? 2 : 3;
            }
        }
        if (level == kind::initial && server()
            && (frame.type == 1
                || (frame.type == 6 && !frame.data.empty() && frame.offset < key(level).fragments.next)))
        {
            initial_probe = true;
        }
        eliciting |= frame.type != 0 && frame.type != 2 && frame.type != 3 && frame.type != 0x1c && frame.type != 0x1d;
        nonprobing |= !probing_frame(frame.type);
        if (frame.type == 0x1a)
        {
            challenge = frame;
        }
        else if (frame.type == 0x1b)
        {
            if (route.path_id)
            {
                extra_challenge(route, frame);
            }
            else
            {
                path_frame(route, frame);
            }
        }
        else if (frame.type == 2 || frame.type == 3)
        {
            if (level != kind::application || !zero_abandoned)
            {
                ack<tracing>(level, frame, active(route));
            }
        }
        else
        {
            if (wire::multipath_frame(frame.type))
            {
                multipath_control(frame);
            }
            else
            {
                handle<tracing>(level, frame, reader.rest.empty() ? &plain.payload : nullptr);
            }
        }
    }
    if (challenge && open)
    {
        if (route.path_id)
        {
            extra_challenge(route, *challenge);
        }
        else
        {
            path_frame(route, *challenge);
        }
    }
    // After its ClientHello is acknowledged a client can only probe with PING.
    // Process all ACKs first, then help a peer still waiting for ServerHello.
    if (initial_probe && open && early_initial_retries < 3 && now - s.last_sent >= std::max(micros(1000), srtt))
    {
        if (auto pending = s.outstanding_payload(kind::initial))
        {
            ++early_initial_retries;
            pending->queued = true;
            s.pending.push_front(std::move(pending));
        }
    }
    if (!zero_abandoned && !route.path_id && level == kind::application && open)
    {
        finish_observation(route, plain.number, nonprobing);
    }
    if (route.path_id && eliciting && open)
    {
        // Once validated, return feedback on the same path so its RTT sample measures that route.
        const auto via = usable(route.path_id) ? route.path_id : selected_path;
        // With no usable path there is nothing to retry on: the next ack-eliciting packet asks again.
        if (usable(via))
        {
            s.ack_at = send_on<tracing>(via, s.ack_frame(now, route.path_id), {}, packet_probe::none, route.path_id)
                           ? never
                           : now;
        }
        return;
    }
    if (eliciting)
    {
        ++s.eliciting;
        auto delay = level == kind::initial || level == kind::handshake || s.eliciting >= 2 || plain.number != expected
                         ? 0
                         : local.ack_delay;
        s.ack_at = std::min(s.ack_at, now + std::chrono::milliseconds(delay));
    }
}

template <bool tracing>
void connection_state::handle(kind level, const wire::frame& f, buffer* single_frame)
{
    if (zero_abandoned && (f.type == 0x18 || f.type == 0x19))
    {
        return;
    }
    if ((f.type == 4 || f.type == 5 || f.type == 0x11 || f.type == 0x15 || (f.type >= 8 && f.type <= 15))
        && stream_closed(f.id))
    {
        return;
    }
    if (f.type >= 8 && f.type <= 15)
    {
        stream_frame(f, level == kind::early, single_frame);
        return;
    }
    switch (f.type)
    {
        case 4:
            stream_frame(f, level == kind::early);
            break;
        case 5:
        {
            if ((f.id & 2) && (f.id & 1) != server())
            {
                throw wire::error(5, "STOP_SENDING on receive-only stream");
            }
            auto stream = stream_for(f.id, true);
            if (!stream->send_reset && (!stream->fin_acked || stream->acknowledged != stream->total))
            {
                stream->peer_stop = f.value;
                stream->send_reset = true;
                abandon_output(*stream);
                enqueue(kind::application, control({4, f.id, f.value, stream->total}));
            }
            break;
        }
        case 6:
            if (!server() && level == kind::initial)
            {
                version_locked = true;
            }
            receive_crypto(level, f);
            break;
        case 7:
            if (server())
            {
                throw wire::error(10, "client sent NEW_TOKEN");
            }
            if (owner->config->tokens)
            {
                owner->config->tokens->save_token(token_key(), f.token);
            }
            break;
        case 0x10:
            remote.max_data = std::max(remote.max_data, f.value);
            break;
        case 0x11:
        {
            if ((f.id & 2) && (f.id & 1) != server())
            {
                throw wire::error(5, "MAX_STREAM_DATA on receive-only stream");
            }
            auto stream = stream_for(f.id, true);
            stream->send_limit = std::max(stream->send_limit, f.value);
            break;
        }
        case 0x12:
        case 0x13:
        {
            if (f.value > (std::uint64_t{1} << 60))
            {
                throw wire::error(7, "excessive MAX_STREAMS");
            }
            auto& limit = f.type == 0x12 ? remote.max_bidi : remote.max_uni;
            limit = std::max(limit, f.value);
            break;
        }
        case 0x14:
            if (window.release_credit(f.value))
            {
                enqueue(kind::application, control({0x10, window.limit}));
            }
            break;
        case 0x15:
        {
            if ((f.id & 2) && (f.id & 1) == server())
            {
                throw wire::error(5, "STREAM_DATA_BLOCKED on send-only stream");
            }
            auto stream = stream_for(f.id, true);
            if (!stream->final_size && stream->window.release_credit(f.value))
            {
                enqueue(kind::application, control({0x11, f.id, stream->window.limit}));
            }
            break;
        }
        case 0x16:
        case 0x17:
            if (f.value > (std::uint64_t{1} << 60))
            {
                throw wire::error(7, "excessive STREAMS_BLOCKED");
            }
            if (f.value == (f.type == 0x17 ? local.max_uni : local.max_bidi))
            {
                advertise_stream_credit(f.type == 0x17, true);
            }
            break;
        case 0x18:
        {
            if (destination.empty())
            {
                throw wire::error(10, "NEW_CONNECTION_ID with zero-length CID");
            }
            retire_before = std::max(retire_before, f.value);
            if (f.id < retire_before || (f.id <= used_peer_id && !peer_ids.contains(f.id)))
            {
                retire_peer_cid(0, f.id, true);
                break;
            }
            auto [it, inserted] = peer_ids.try_emplace(
                f.id,
                peer_cid{buffer(f.data.begin(), f.data.end()), buffer(f.token.begin(), f.token.end()), {}}
            );
            if (!inserted && (!same(f.data, it->second.id) || !same(f.token, it->second.token)))
            {
                throw wire::error(10, "inconsistent NEW_CONNECTION_ID");
            }
            if (inserted)
            {
                for (const auto& [id, mp] : paths)
                {
                    for (const auto& [seq, cid] : mp.peer_ids)
                    {
                        if (same(f.data, cid.id) || same(f.token, cid.token))
                        {
                            throw wire::error(10, "reused QUIC CID or reset token");
                        }
                    }
                }
                for (const auto& [n, prior] : peer_ids)
                {
                    if (n != f.id && (prior.id == it->second.id || prior.token == it->second.token))
                    {
                        throw wire::error(10, "reused QUIC CID or reset token");
                    }
                }
                it->second.reset_index = owner->register_reset(f.token, shared_from_this());
            }
            while (!peer_ids.empty() && peer_ids.begin()->first < retire_before)
            {
                retire_peer_cid(0, peer_ids.begin()->first, true);
                owner->reset_routes.erase(peer_ids.begin()->second.reset_index);
                peer_ids.erase(peer_ids.begin());
            }
            if (peer_ids.size() > local.cid_limit)
            {
                throw wire::error(9, "peer supplied too many CIDs");
            }
            if (candidate && candidate->cid < retire_before)
            {
                abandon_path();
            }
            if (current_id < retire_before)
            {
                current_id = peer_ids.begin()->first;
                used_peer_id = std::max(used_peer_id, current_id);
                destination = peer_ids.begin()->second.id;
            }
            break;
        }
        case 0x19:
        {
            // RFC 9000, Section 19.16: retiring a sequence number never sent is a PROTOCOL_VIOLATION. A queued
            // NEW_CONNECTION_ID has not been sent; accepting it let one packet retire a chain of CIDs that each
            // retirement had just issued.
            const auto announced = id_announcements.find(f.value);
            if (f.value >= next_id || (announced != id_announcements.end() && !announced->second->latest_packet))
            {
                throw wire::error(10, "retired unsent QUIC CID");
            }
            if (auto it = local_ids.find(f.value); it != local_ids.end())
            {
                if (it->second == packet_destination)
                {
                    throw wire::error(10, "retired destination CID of enclosing packet");
                }
                owner->routes.erase(it->second);
                local_ids.erase(it);
                if (announced != id_announcements.end())
                {
                    announced->second->done = true; // Never retransmit a retired CID.
                    id_announcements.erase(announced);
                }
                issue_id();
            }
            break;
        }
        case 0x30:
        case 0x31:
            if (f.value > local.max_datagram_frame_size)
            {
                throw wire::error(10, "DATAGRAM exceeds advertised limit");
            }
            if (datagrams.size() < datagram_queue_limit)
            {
                auto payload = std::as_bytes(f.data);
                datagrams.emplace_back(payload.begin(), payload.end());
            }
            break;
        case 0x1c:
        case 0x1d:
            (f.type == 0x1d ? peer_application_error : peer_transport_error) = f.value;
            failure = std::make_exception_ptr(
                std::system_error(
                    std::make_error_code(connected ? std::errc::connection_aborted : std::errc::protocol_error)
                )
            );
            if constexpr (tracing)
            {
                finish_log("remote", "unspecified", f.value, f.type == 0x1d);
            }
            drain();
            break;
        case 0x1e:
            if (server())
            {
                throw wire::error(10, "client sent HANDSHAKE_DONE");
            }
            confirmed = true;
            discard(kind::handshake);
            break;
        default:
            break;
    }
}

void connection_state::issue_id()
{
    auto id = owner->cid();
    auto data = control({0x18, next_id, 0});
    wire::integer(data, 1, id.size());
    wire::append(data, id);
    wire::append(data, owner->reset_token(id));
    local_ids.emplace(next_id, id);
    owner->routes[id] = weak_from_this();
    id_announcements.emplace(next_id++, enqueue(kind::application, std::move(data)));
}

void connection_state::retire_peer_cid(std::uint32_t path_id, std::uint64_t sequence, bool from_peer)
{
    auto& retiring = path_id ? paths.at(path_id).peer_retirements : peer_retirements;
    std::erase_if(retiring, [](const auto& entry) { return entry.second->done; });
    if (retiring.contains(sequence))
    {
        return;
    }
    if (from_peer && retiring.size() >= max_unacknowledged_retirements)
    {
        throw wire::error(9, "too many unacknowledged QUIC CID retirements");
    }
    auto frame = path_id ? control({wire::path_retire_cid, path_id, sequence}) : control({0x19, sequence});
    retiring.emplace(sequence, enqueue(kind::application, std::move(frame)));
}

void connection_state::rotate()
{
    check();
    if (candidate)
    {
        throw std::logic_error("QUIC path validation in progress");
    }
    auto it = peer_ids.upper_bound(current_id);
    if (it == peer_ids.end())
    {
        throw std::logic_error("peer has no spare QUIC connection ID");
    }
    retire_peer_cid(0, current_id, false);
    owner->reset_routes.erase(peer_ids.at(current_id).reset_index);
    retire_before = it->first;
    peer_ids.erase(current_id);
    current_id = it->first;
    used_peer_id = std::max(used_peer_id, current_id);
    destination = it->second.id;
}

template bool connection_state::send_packet<
    false>(kind, bytes, item, const path_view*, bytes, packet_probe, stamp, std::optional<std::uint32_t>);
template bool connection_state::send_packet<
    true>(kind, bytes, item, const path_view*, bytes, packet_probe, stamp, std::optional<std::uint32_t>);
template void connection_state::frames<false>(kind, wire::plaintext, std::size_t, path_view);
template void connection_state::frames<true>(kind, wire::plaintext, std::size_t, path_view);
template void connection_state::handle<false>(kind, const wire::frame&, buffer*);
template void connection_state::handle<true>(kind, const wire::frame&, buffer*);
template void connection_state::receive<false>(const wire::header&, bytes, path_view);
template void connection_state::receive<true>(const wire::header&, bytes, path_view);
} // namespace pace::quic::detail
