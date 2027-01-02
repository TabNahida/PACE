#include "quic/core/state.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <type_traits>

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

std::size_t connection_state::pending_packet_size(kind level, const item& content, std::size_t known_size) const
{
    const auto cid_size = level == kind::application && responding_to_migration()
                              ? peer_ids.at(candidate->cid).id.size()
                              : destination.size();
    const auto body = known_size ? known_size : content->frame_size();
    const auto size = layout(level, cid_size, source.size(), token.size(), body, level == kind::initial).size();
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
    if (content->data.front() != std::byte{wire::crypto_frame::first}
        || pending_packet_size(kind::initial, content) <= base_mtu)
    {
        return;
    }
    wire::reader frame{content->data};
    const auto crypto = std::get<wire::crypto_frame>(wire::read_frame(frame, kind::initial));
    const auto offset = crypto.offset;
    const auto data = crypto.data;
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

    auto first = wire::encode(wire::crypto_frame{offset, data.first(length)});
    auto rest = wire::encode(wire::crypto_frame{offset + length, data.subspan(length)});
    auto part = item::make(transmission{.data = std::move(rest)});
    part->losses = content->losses;
    part->first_loss = content->first_loss;
    s.pending.insert(std::next(s.pending.begin()), std::move(part));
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
            tracing>(kind::application, payload, std::move(content), nullptr, {}, purpose, nullptr, ack_path);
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
        nullptr,
        ack_path
    );
}

template bool connection_state::send_on<true>(std::uint32_t, bytes, item, packet_probe, std::optional<std::uint32_t>);
template bool connection_state::send_on<false>(std::uint32_t, bytes, item, packet_probe, std::optional<std::uint32_t>);

namespace
{
struct packet_options
{
    kind level;
    const path_view* probe;
    bytes probe_cid;
    packet_probe purpose;
    std::optional<std::uint32_t> ack_path;
    std::optional<ack_delay_slot> ack_delay;
};

struct scheduled_application
{
    static constexpr auto level = kind::application;
    static constexpr const path_view* probe = nullptr;
    static constexpr bytes probe_cid{};
    static constexpr auto purpose = packet_probe::none;
    static constexpr std::optional<std::uint32_t> ack_path{};
    static constexpr std::optional<ack_delay_slot> ack_delay{};
};

// A whole immutable STREAM on a batched primary port. The packet builder
// still guards keys, credit, pacing and admission for every packet.
struct scheduled_stream : scheduled_application
{
    const port_ref& output;
    bool same_batch;
};

// Same primary path as a full STREAM packet, while retaining the
// regular packet builder's ACK and flow-control checks for short frames.
struct scheduled_bundle : scheduled_application
{
    std::size_t count{}, size{}, frame_budget{};
};
} // namespace

bool connection_state::send_bundle(
    item content,
    pacing_turn& turn,
    std::size_t count,
    std::size_t size,
    std::size_t frame_budget
)
{
    return assemble_packet<false>(scheduled_bundle{{}, count, size, frame_budget}, {}, content, &turn, 0);
}

template <bool tracing>
bool connection_state::send_packet(
    kind level,
    bytes payload,
    item standalone,
    const path_view* probe,
    bytes probe_cid,
    packet_probe purpose,
    pacing_turn* turn,
    std::optional<std::uint32_t> ack_path,
    std::optional<ack_delay_slot> ack_delay,
    std::size_t ready_budget
)
{
    return assemble_packet<tracing>(
        packet_options{level, probe, probe_cid, purpose, ack_path, ack_delay},
        payload,
        standalone,
        turn,
        ready_budget
    );
}

// Stay in the ready queue while consecutive full STREAMs are eligible.
// Every packet is admitted and charged separately. Return to flush for a
// due ACK before looking at the next frame, even if it is already ready.
bool connection_state::send_stream_run(packet_space& packets, pacing_turn& turn, std::size_t budget)
{
    // At most eight consecutive full STREAMs waiting for the same writer
    // share one recovery timestamp. Restart after an ACK, a different frame
    // type or any return to flush. Pacing and admission stay per packet.
    constexpr unsigned clock_group = 8;
    unsigned consecutive = 0;
    std::size_t before_tail = 0;
    item standalone;
    const auto can_attach_ack = [&]
    {
        if (before_tail)
        {
            --before_tail;
            return false;
        }
        if (!packets.may_piggyback(std::max(micros(1000), srtt / 4), &turn))
        {
            return false;
        }
        // A full STREAM may leave too little room even with a one-byte
        // ACK Delay. Keep the feedback pending for a shorter packet or
        // its deadline. Recheck the current ranges and MTU on every send.
        const auto minimum = packets.minimum_ack_size(0, multipath());
        const auto length = layout(kind::application, destination.size(), 0, 0, budget, false).size();
        if (length + minimum > send_mtu(0))
        {
            return false;
        }
        // A longer first segment followed by a full STREAM closes a GSO
        // message after just two packets. Prefer a short, already queued FIN
        // for feedback that is not due. Never move a STREAM or change the
        // ACK timer. A blocked run forgets the hint and retries normally.
        if (packets.ack_at > turn.time && primary_port()->segment_payload_limit && packets.pending.size() > 2
            && path.builtin_window())
        {
            const auto& pending = packets.pending;
            const auto end = std::min<std::size_t>(pending.size(), stream_buffer::ready_limit);
            for (std::size_t i = 1; i < end; ++i)
            {
                const auto& next = *pending[i];
                if (!next.scheduled || next.done || next.unreliable || !next.shared_payload || next.transmitted())
                {
                    break;
                }
                const auto size = next.encoded_size();
                if (size == budget)
                {
                    continue;
                }
                // Leave room for a larger ACK Delay and exclude tails
                // which could be bundled with the following frame.
                if (i >= 2 && next.fin && size + minimum + 7 <= budget
                    && (i + 1 == pending.size() || pending[i + 1]->encoded_size() > budget - size)
                    && in_flight() + (i + 1) * length <= path.window(path.controller))
                {
                    before_tail = i - 1;
                    return false;
                }
                break;
            }
        }
        return true;
    };
    for (;;)
    {
        if (next_send > turn.time)
        {
            return false;
        }
        const auto& frame = *packets.pending.front();
        const auto& output = primary_port();
        if (output->batched && !output->transformed && frame.shared_payload && !frame.unreliable && !zero_abandoned
            && !candidate && !closing && send_retry_at == never && !can_attach_ack())
        {
            const scheduled_stream stream{{}, output, consecutive++ % clock_group != 0};
            if (!assemble_packet<false>(stream, {}, standalone, &turn, budget))
            {
                return false;
            }
        }
        else
        {
            consecutive = 0;
            if (!send_packet<
                    false>(kind::application, frame.data, {}, nullptr, {}, packet_probe::none, &turn, {}, {}, budget))
            {
                return false;
            }
        }
        if (packets.pending.empty() || packets.ack_at <= turn.time)
        {
            return true;
        }
        auto& next = *packets.pending.front();
        if (!next.scheduled || next.done || next.encoded_size() != budget || drop_abandoned(next))
        {
            return true;
        }
    }
}

template <bool tracing, class Options>
bool connection_state::assemble_packet(
    const Options& options,
    bytes payload,
    item& standalone,
    pacing_turn* turn,
    std::size_t ready_budget
)
{
    constexpr bool scheduled = std::is_same_v<Options, scheduled_stream>;
    const auto level = options.level;
    auto* probe = options.probe;
    auto probe_cid = options.probe_cid;
    const auto purpose = options.purpose;
    const auto& ack_path = options.ack_path;
    const auto& ack_delay = options.ack_delay;
    std::optional<path_view> surviving;
    if (!scheduled && level == kind::application && !probe && zero_abandoned)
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
    const auto& content = (scheduled || ready_budget) ? s.pending.front() : standalone;
    auto& tx = key(level).tx;
    if (!tx)
    {
        return false;
    }
    if (!closing && send_retry_at != never && send_retry_at > now())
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
    if (!scheduled && !probe && level == kind::application && responding_to_migration())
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
    const auto& socket = [&]() -> const port_ref&
    {
        if constexpr (scheduled)
        {
            return options.output;
        }
        return probe ? probe->socket : primary_port();
    }();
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

    constexpr bool bundled = std::is_same_v<Options, scheduled_bundle>;
    const auto gather = bundled || (!scheduled && content && payload.empty() && !content->parts.empty());
    const auto visit_frames = [&](const auto& visit)
    {
        if constexpr (bundled)
        {
            std::for_each_n(s.pending.begin(), options.count, visit);
        }
        else
        {
            for (const auto& part : content->parts)
            {
                visit(part);
            }
        }
    };
    const bool shared = scheduled || (content && content->shared_payload);
    const auto payload_size = [&]
    {
        if constexpr (bundled)
        {
            return options.size;
        }
        return scheduled ? ready_budget : (gather || shared ? content->frame_size() : payload.size());
    }();
    buffer piggybacked_ack;
    if (content && (level == kind::initial || level == kind::handshake) && !s.received.empty())
    {
        // Repeat the current ACK with handshake data. Losing an ACK-only datagram
        // must not deprive a peer that received our TLS flight of an RTT sample.
        auto ack = s.ack_frame(now());
        const auto with_ack = packet_size(payload_size + ack.size()).size();
        if (with_ack <= base_mtu && (!server() || address_valid || sent_bytes + with_ack <= 3 * received_bytes))
        {
            piggybacked_ack = std::move(ack);
        }
    }
    else if (
        !scheduled && content && !content->unreliable && level == kind::application && !probe && stalled_since == never
    )
    {
        // Behind a blocked writer the standalone ACK needs a later ACK Delay.
        // A DATAGRAM without a length must remain the last frame in its packet.
        if (const auto at = s.piggyback_time([this] { return now(); }, std::max(micros(1000), r.srtt / 4), turn))
        {
            const auto base = packet_size(payload_size).size();
            const auto mtu = send_mtu(0);
            if (base < mtu)
            {
                piggybacked_ack = s.piggyback_ack(*at, multipath(), mtu - base);
            }
        }
    }
    const bool paced = scheduled || (level == kind::application && (content || purpose == packet_probe::mtu));
    // Store the coverage of the encoded ACK, not later arrivals while submitting it.
    const auto ack_through = piggybacked_ack.empty() ? 0 : s.expected();
    const auto& binding = controller_for(path_id);
    const auto burst = socket->batched && turn
                           ? pacing_batch(binding.rate(binding.controller), r.delivered, send_mtu(path_id))
                           : pacing_burst;
    // A shorter handoff limits the queued prefix, never the path's pacing
    // credit. Accepted bytes wake the writer without waiting on a new timer.
    const auto limit = (scheduled || turn) ? std::min(turn->payload_limit, burst) : burst;
    // One eligible jumbo datagram may exceed the earned batch budget. Charge its full pacing interval.
    const auto available =
        !r.queued_bytes ? std::max(limit, send_mtu(path_id)) : limit - std::min(limit, r.queued_bytes);
    auto payload_limit = std::numeric_limits<std::uint64_t>::max();
    if (scheduled || (content && purpose != packet_probe::pto))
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
    // Only CONNECTION_CLOSE bypasses this check and it never creates a recovery record.
    static_assert(local_port::limit <= std::numeric_limits<decltype(sent_packet::size)>::max() / ethernet_payload);
    if (!closing && !socket->has_room(size))
    {
        if (purpose != packet_probe::validation && r.output_blocked != socket)
        {
            clear_output_waiter(path_id);
            socket->waiters.emplace(std::pair{this, path_id}, weak_from_this());
            r.output_blocked = socket;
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
    std::optional<ack_stamp> restamp;
    const auto route = [&](const std::shared_ptr<send_slab>& block,
                           const std::shared_ptr<crypto::header_protection>& mask) -> route_pin
    {
        const auto* source = probe ? probe->source : primary_source(socket);
        const bool reusable = turn && !probe && !restamp;
        if (reusable && turn->route && turn->route->slab == block && turn->route->header_key == mask
            && turn->route->matches(peer, source))
        {
            return turn->route;
        }
        auto snapshot = route_pin::make(probe ? probe->peer : peer, source, weak_from_this(), block, mask, restamp);
        if (reusable)
        {
            turn->route = snapshot;
        }
        return snapshot;
    };
    route_pin target;
    std::span<std::byte> region;
    std::uint8_t number_offset{};
    // send_stream_run only hands off full application STREAMs on a
    // batched, untransformed primary port. The reserved header covers
    // every destination ID, including after rotation.
    if (scheduled
        || (!tracing && turn && level == kind::application && socket->batched && !socket->transformed && !probe
            && !closing && size <= ethernet_payload))
    {
        // Pin the slab and the current header context before sealing. Contiguous
        // packets on this route only need a single ownership transfer per slot.
        // A turn already pins the last slab. Reuse its remaining bytes on
        // this writer, even if its queue was drained between two packets.
        // The route below still checks the source, peer and header context.
        const auto* prior = turn->route ? turn->route->slab.get() : nullptr;
        const auto& block = prior && prior->writer == socket.get() && size <= prior->data.size() - prior->used
                                ? turn->route->slab
                                : socket->select_slab(size);
        // Only sustained full-sized runs need extra contiguous storage.
        target = scheduled && !block && s.pending.size() >= pacing_batch_packets / 4
                     ? route(socket->flight_block(size), tx->header_key())
                     : route(block, tx->header_key());
        if (target->slab)
        {
            region = target->slab->append(size);
        }
        // Outstanding sends can pin the worker's slabs. Keep sealing and
        // batching short headers in the port's ordinary packet buffers.
        auto sealed = region;
        if (region.empty())
        {
            packet = socket->take_buffer(size);
            packet.resize(size);
            sealed = packet;
        }
        number_offset = static_cast<std::uint8_t>(1 + destination_id.size());
        if (gather || includes_ack || shared)
        {
            // Pack the entire plaintext into its final storage. Control frames and their accompanying
            // ACK then join the same header-protection and UDP batch as neighboring STREAM packets.
            auto body = sealed.subspan(number_offset + 4, plan.body);
            auto out = body.begin();
            const auto write_slice = [&](const transmission& frame)
            {
                const auto header =
                    body.subspan(static_cast<std::size_t>(out - body.begin()), frame.shared_header_size);
                wire::stream_frame::write_header(header, frame.stream.id(), frame.offset, frame.bytes, frame.fin);
                out += frame.shared_header_size;
                if (!frame.data.empty())
                {
                    out = std::ranges::copy(frame.data, out).out;
                }
                out = std::ranges::copy(frame.payload_tail(), out).out;
            };
            if (gather)
            {
                visit_frames(
                    [&](const auto& part)
                    {
                        if (part->shared_payload)
                        {
                            write_slice(*part);
                        }
                        else
                        {
                            out = std::ranges::copy(part->data, out).out;
                        }
                    }
                );
            }
            else if (shared)
            {
                write_slice(*content);
            }
            else
            {
                out = std::ranges::copy(payload, out).out;
            }
            if constexpr (!scheduled)
            {
                out = std::ranges::copy(piggybacked_ack, out).out;
                std::fill(out, body.end(), std::byte{});
            }
            tx->seal_short_payload(sealed, destination_id, flags, pn, body);
        }
        else
        {
            tx->seal_short_payload(sealed, destination_id, flags, pn, payload);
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
            socket->take_buffer(size)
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
            visit_frames([&](const auto& part) { part->append_to(packet); });
        }
        else if (shared)
        {
            content->append_to(packet);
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
        if (ack_delay && level == kind::application && !content && !closing && !socket->transformed
            && ack_delay->offset != std::numeric_limits<std::size_t>::max()
            && (socket->writing || !socket->packets.empty()))
        {
            // Only deferred two-byte fields need a timestamp. Both offsets
            // lie inside this UDP datagram, never in the stream's address space.
            if (packet.size() > std::numeric_limits<std::uint32_t>::max() || ack_delay->offset >= payload.size()
                || payload.size() - ack_delay->offset < 2)
            {
                throw std::logic_error("invalid queued QUIC ACK delay field");
            }
            restamp.emplace(
                ack_delay->largest_time,
                key_epoch,
                static_cast<std::uint32_t>(header_size),
                static_cast<std::uint32_t>(header_size + ack_delay->offset)
            );
        }
        else
        {
            tx->seal(packet, header_size, pn, path_id);
        }
    }
    if (level == kind::application)
    {
        ++tx_generation_count;
    }
    if (closing)
    {
        close_packet = packet;
    }
    if (!target)
    {
        target = route({}, {});
    }
    std::optional<std::size_t> tuple;
    if constexpr (tracing)
    {
        if (log)
        {
            tuple = log->assign_tuple(socket->local, target->peer);
            if (!on_candidate)
            {
                r.qlog_tuple = tuple;
            }
        }
    }
    const bool marking = level == kind::application && content && !on_candidate && (!probe || usable(path_id))
                         && purpose == packet_probe::none && mark_ecn(path_id, *socket);
    const auto route_id = on_candidate ? candidate->id : active_route_id;
    const bool datagram = content && content->datagram;
    std::optional<queued_packet> metadata;
    if (!closing)
    {
        metadata = queued_packet{
            .level = level,
            .purpose = purpose,
            .paced = paced,
            .candidate = on_candidate,
            .congestion_limited = (content && purpose != packet_probe::pto) || purpose == packet_probe::mtu,
            .response = purpose == packet_probe::validation && !payload.empty()
                        && payload.front() == std::byte{wire::path_response_frame::first},
            .datagram = datagram,
            .needs_stamp = restamp.has_value(),
            .number = pn,
            .generation = send_generation,
            .route_id = route_id,
            .stalls = r.stalls,
            .size = static_cast<std::uint32_t>(size),
            .ack_path = includes_ack ? std::optional<std::uint32_t>(0) : ack_path
        };
    }
    bool filtered = false;
    const bool accepted = owner->enqueue_packet(
        std::move(target),
        std::move(packet),
        socket.get(),
        on_candidate || path_id,
        marking,
        path_id,
        level == kind::application && purpose != packet_probe::mtu && !on_candidate && socket->can_probe_mtu,
        metadata,
        &filtered,
        region,
        number_offset,
        closing
    );
    if (accepted && !closing)
    {
        s.awaiting_send.push_back(pn);
    }
    if (accepted && closing)
    {
        close_output = socket;
        close_sequence = socket->queued;
    }
    if (!accepted)
    {
        s.skip(pn);
    }
    if (!accepted && !filtered)
    {
        send_retry_at = now() + micros(1000);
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
        send_retry_at = now() + micros(1000);
        return false;
    }
    if (filtered && datagram)
    {
        // A simulated network drop has no socket completion.
        ++datagram_counts.sent;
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
        s.sent_ack(now());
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
    if (scheduled || content)
    {
        const auto now = [&]
        {
            if constexpr (scheduled)
            {
                if (options.same_batch)
                {
                    return s.last_sent;
                }
            }
            return this->now();
        }();
        if (idle_restart)
        {
            idle_since = now;
            idle_restart = false;
        }
        content->latest_packet = pn;
        // Publish every packet number before a slot rotates. The scheduler
        // can inspect preceding frames while packing a backlog's next tail.
        // A scheduled_stream owns one full frame on the primary path.
        // Only bundles and the general path can have child frames.
        if constexpr (!scheduled)
        {
            visit_frames([pn](const item& part) { part->latest_packet = pn; });
        }
        // Observe the queue before replenishing any scheduled stream.
        // After admission, transfer each reference to its reserved slot.
        const auto limited = [&]
        {
            if constexpr (bundled)
            {
                const bool drains = s.pending.size() == options.count;
                for (std::size_t i = 0; i < options.count; ++i)
                {
                    content->parts.push_back(s.pop_pending(options.frame_budget));
                }
                return drains;
            }
            if constexpr (scheduled)
            {
                return s.pending.size() <= 1;
            }
            return space(level).pending.size() <= std::max<std::size_t>(1, content->parts.size());
        }();
        // The entire first flight shares a new delivery epoch. Otherwise only its
        // first packet excludes the time spent idle before a direction change.
        if (!r.flight)
        {
            r.last_delivery = r.last_delivery_sent = now;
        }
        const auto order = on_candidate || r.minimum == micros::max() ? 0 : r.history.sent();
        auto& inserted = s.sent.emplace_or_assign(
            pn,
            [&]
            {
                return sent_packet{
                    .content = (scheduled || ready_budget) ? s.pop_pending(ready_budget) : std::move(standalone),
                    .time = now,
                    .size = static_cast<std::uint32_t>(size),
                    .limited = limited,
                    .phase = sent_phase,
                    .ect0 = marked,
                    .filtered = filtered,
                    .packet_type = level,
                    .delivered = r.delivered,
                    .delivery_time = r.last_delivery,
                    .delivery_sent = r.last_delivery_sent,
                    .send_order = order,
                    .route_id = route_id,
                    .ack_through = includes_ack ? ack_through : 0,
                };
            }
        );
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
        if (scheduled || turn)
        {
            const auto timing = turn->pace(r.next_send, size, rate, burst);
            r.next_send = timing.next_send;
            inserted.pacing_charge = timing.charge;
        }
        else
        {
            inserted.pacing_charge = pacing_interval(size, rate);
            r.next_send = std::max(r.next_send, now - std::chrono::nanoseconds(2 * base_mtu * nanos_per_second / rate))
                          + inserted.pacing_charge;
        }
    }
    return true;
}

bool connection_state::stamp_ack(outgoing_packet& packet)
{
    if (!packet.quic || !packet.quic->needs_stamp)
    {
        return true;
    }
    auto& quic = *packet.quic;
    if (!packet.route->delay)
    {
        return false;
    }
    const auto& deferred = *packet.route->delay;
    auto& tx = key(kind::application).tx;
    if (!tx || deferred.keys != key_epoch)
    {
        return false;
    }
    const auto now = this->now();
    // ACK Delay in units of 2^3 microseconds, the ack_delay_exponent this endpoint advertises.
    const auto waited = std::max(micros::zero(), std::chrono::duration_cast<micros>(now - deferred.largest_time));
    const auto units = static_cast<std::uint64_t>(waited.count()) / 8;
    if (units > 0x3fff)
    {
        return false; // Past the two-byte field: the ACK is built anew with a field that holds its delay.
    }
    auto& data = packet.data;
    data[deferred.delay_field] = static_cast<std::byte>(0x40 | (units >> 8));
    data[deferred.delay_field + 1] = static_cast<std::byte>(units & 0xff);
    tx->seal(data, deferred.header_size, quic.number, packet.path_id);
    quic.needs_stamp = false;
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
    ++key_epoch;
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
                    log->known_tuple(route.socket->local, route.peer),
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
                    log->assign_tuple(route.socket->local, route.peer)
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
            s.submitting.clear();
            s.acked_submitting.clear();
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
        backoff = unanswered_probes = 0;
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
                    log->assign_tuple(route.socket->local, route.peer)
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
        backoff = unanswered_probes = 0;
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
        if (previous_rx && now() < previous_expiry)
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
                previous_expiry = now() + 3 * pto(true);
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
            r.qlog_tuple = log->assign_tuple(route.socket->local, route.peer);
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
        && send_retry_at == never && app.pending.empty() && app.ack_at > now())
    {
        refresh();
    }
    else
    {
        schedule();
    }
    if (!incoming.empty())
    {
        notify(true);
    }
    else
    {
        notify();
    }
}

void connection_state::issue_id()
{
    auto id = owner->cid();
    const auto reset = owner->reset_token(id);
    auto data = wire::encode(wire::new_connection_id_frame{next_id, 0, id, reset});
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
    auto frame = path_id ? wire::encode(wire::path_retire_connection_id_frame{path_id, {sequence}})
                         : wire::encode(wire::retire_connection_id_frame{sequence});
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

template bool connection_state::send_packet<false>(
    kind,
    bytes,
    item,
    const path_view*,
    bytes,
    packet_probe,
    pacing_turn*,
    std::optional<std::uint32_t>,
    std::optional<ack_delay_slot>,
    std::size_t
);
template bool connection_state::send_packet<true>(
    kind,
    bytes,
    item,
    const path_view*,
    bytes,
    packet_probe,
    pacing_turn*,
    std::optional<std::uint32_t>,
    std::optional<ack_delay_slot>,
    std::size_t
);
template void connection_state::receive<false>(const wire::header&, bytes, path_view);
template void connection_state::receive<true>(const wire::header&, bytes, path_view);
} // namespace pace::quic::detail
