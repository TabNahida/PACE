#include "quic/core/state.hpp"

#include <iterator>
#include <variant>

// The frames of an authenticated packet: the packet-level accounting in frames(), and one on_frame() handler per frame
// type. A new frame type needs only its handler here.
namespace pace::quic::detail
{
template <bool tracing>
void connection_state::frames(kind level, wire::plaintext plain, std::size_t packet_size, path_view route)
{
    if (plain.payload.empty())
    {
        throw wire::error(10, "empty authenticated QUIC packet");
    }
    auto& s = route.path_id ? paths.at(route.path_id).packets : space(level);
    auto now = this->now();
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
                    log->known_tuple(route.socket->local, route.peer),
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
                log->assign_tuple(route.socket->local, route.peer),
                false,
                route.path_id
            );
        }
    }
    // Only a packet processed successfully restarts the idle timer (RFC 9000, Section 10.1):
    // not a duplicate, nor one from a tuple that was not admitted.
    idle_since = last_received = now;
    idle_restart = true;
    keep_alive_sent = false;
    if (route.path_id)
    {
        observe_extra(route, packet_size);
    }
    wire::reader reader{plain.payload};
    const auto delivered_before = delivered;
    frame_context context{level, &route};
    while (!reader.rest.empty() && open)
    {
        const auto frame = wire::read_frame(reader, level);
        // A STREAM frame that ends the packet may take over its plaintext buffer.
        context.payload = reader.rest.empty() ? &plain.payload : nullptr;
        std::visit([&](const auto& typed) { receive_frame<tracing>(context, typed); }, frame);
    }
    if (context.challenge && open)
    {
        if (route.path_id)
        {
            extra_challenge(route, context.challenge->data);
        }
        else
        {
            path_challenge(route, context.challenge->data);
        }
    }
    // After its ClientHello is acknowledged a client can only probe with PING.
    // Process all ACKs first, then help a peer still waiting for ServerHello.
    if (context.initial_probe && open && early_initial_retries < 3 && now - s.last_sent >= std::max(micros(1000), srtt))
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
        finish_observation(route, plain.number, context.nonprobing);
    }
    if (route.path_id && context.eliciting && open)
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
    if (context.eliciting)
    {
        ++s.eliciting;
        s.eliciting_through = std::max(s.eliciting_through, plain.number + 1);
        // A peer can probe with PING while acknowledging the last burst. If there
        // is no more data to carry feedback, return it promptly. Require newly
        // delivered bytes so repeated probes cannot force an ACK for every packet.
        const bool late_probe = context.probe_only && level == kind::application && delivered != delivered_before
                                && s.pending.empty() && confirmed && !ack_rate.received_sequence && !multipath();
        // A blocked opener may have sent STREAMS_BLOCKED with its last
        // request. The next request cannot carry an ACK if the peer waits
        // for that ACK to grant MAX_STREAMS. Recheck after all frames,
        // including any new credit in this packet, and hurry at most one
        // response per reported limit.
        const bool credit_fin = context.credit_fin && awaiting_bidi_credit && streams_blocked_at[0] == remote.max_bidi
                                && level == kind::application && s.pending.empty() && confirmed
                                && !ack_rate.received_sequence && !multipath();
        if (credit_fin)
        {
            awaiting_bidi_credit = false;
        }
        const bool immediate =
            level == kind::initial || level == kind::handshake
            || acknowledge_now(s, plain.number, expected, route.ecn, context.immediate_ack || late_probe || credit_fin);
        s.ack_at = std::min(s.ack_at, immediate ? now : now + ack_rate.max_delay);
    }
}

bool connection_state::acknowledge_now(
    packet_space& s,
    std::uint64_t number,
    std::uint64_t expected,
    unsigned ecn,
    bool requested
)
{
    // draft-ietf-quic-ack-frequency-14, Section 6. Its defaults, a threshold and a reordering threshold of 1, are
    // RFC 9000's: every second ack-eliciting packet, and any packet out of order, is acknowledged at once.
    const auto& rate = ack_rate;
    const bool ce = ecn == 3;
    const bool ce_onset = ce && !s.last_ce;
    s.last_ce = ce;
    if (requested || s.eliciting > rate.threshold || (rate.threshold > 1 && ce_onset))
    {
        return true;
    }
    if (rate.reordering <= 1)
    {
        return rate.reordering && number != expected;
    }
    return s.reordered(number, rate.reordering);
}

template <bool tracing, class T>
void connection_state::receive_frame(frame_context& context, const T& frame)
{
    if constexpr (wire::is_multipath<T>)
    {
        if (!multipath())
        {
            throw wire::error(10, "multipath frame without negotiation");
        }
        if constexpr (requires { frame.path_id; })
        {
            if (frame.path_id > local_path_limit)
            {
                throw wire::error(10, "path exceeds advertised limit");
            }
            if (!frame.path_id)
            {
                if (zero_abandoned)
                {
                    context.eliciting |= T::ack_eliciting;
                    return;
                }
                // On path 0, PATH_ACK, PATH_NEW_CONNECTION_ID and PATH_RETIRE_CONNECTION_ID are the single-path frames.
                if constexpr (requires { frame.single_path(); })
                {
                    receive_frame<tracing>(context, frame.single_path());
                    return;
                }
            }
        }
    }
    on_frame<tracing>(context, frame);
    context.count(frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::padding_frame&)
{
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::ping_frame&)
{
    // A server's Initial PING, or a repeated ClientHello, says the client still waits for the server's Initial.
    if (context.level == kind::initial && server())
    {
        context.initial_probe = true;
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::ack_frame& frame)
{
    if (context.level != kind::application || !zero_abandoned)
    {
        ack<tracing>(context.level, frame, context.route && active(*context.route));
        if (context.level == kind::application && owner->config->request_ack_frequency)
        {
            update_ack_frequency(now());
        }
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::reset_stream_frame& frame)
{
    if (!stream_closed(frame.stream_id))
    {
        receive_stream(frame.stream_id, frame.final_size, {}, true, frame.error, context.level == kind::early);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::stop_sending_frame& frame)
{
    if (stream_closed(frame.stream_id))
    {
        return;
    }
    if ((frame.stream_id & 2) && (frame.stream_id & 1) != server())
    {
        throw wire::error(5, "STOP_SENDING on receive-only stream");
    }
    auto stream = stream_for(frame.stream_id, true);
    // The peer reads no more. Answer with RESET_STREAM, unless the stream was already reset or delivered; what a
    // RESET_STREAM_AT still delivers is no longer needed (draft-ietf-quic-reliable-stream-reset-11, Section 5.4).
    const bool unfinished = !stream->send_reset && (!stream->fin_acked || stream->acknowledged != stream->total);
    if (unfinished || (stream->send_reset && stream->reliable_size))
    {
        stream->peer_stop = frame.error;
        reset_sending(*stream, frame.error, 0);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::crypto_frame& frame)
{
    const auto level = context.level;
    if (level == kind::initial && server() && !frame.data.empty() && frame.offset < key(level).fragments.next)
    {
        context.initial_probe = true;
    }
    if (!server() && level == kind::initial)
    {
        version_locked = true;
    }
    receive_crypto(level, frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::new_token_frame& frame)
{
    if (server())
    {
        throw wire::error(10, "client sent NEW_TOKEN");
    }
    if (owner->config->tokens)
    {
        owner->config->tokens->save_token(token_key(), frame.token);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::stream_frame& frame)
{
    if (!stream_closed(frame.stream_id))
    {
        context.credit_fin |= receive_stream(
            frame.stream_id,
            frame.offset,
            frame.data,
            frame.fin,
            std::nullopt,
            context.level == kind::early,
            context.payload
        );
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::max_data_frame& frame)
{
    remote.max_data = std::max(remote.max_data, frame.maximum);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::max_stream_data_frame& frame)
{
    if (stream_closed(frame.stream_id))
    {
        return;
    }
    if ((frame.stream_id & 2) && (frame.stream_id & 1) != server())
    {
        throw wire::error(5, "MAX_STREAM_DATA on receive-only stream");
    }
    auto stream = stream_for(frame.stream_id, true);
    stream->send_limit = std::max(stream->send_limit, frame.maximum);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::max_streams_frame& frame)
{
    if (frame.maximum > (std::uint64_t{1} << 60))
    {
        throw wire::error(7, "excessive MAX_STREAMS");
    }
    auto& limit = frame.unidirectional ? remote.max_uni : remote.max_bidi;
    if (!frame.unidirectional && frame.maximum > limit)
    {
        awaiting_bidi_credit = false;
    }
    limit = std::max(limit, frame.maximum);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::data_blocked_frame& frame)
{
    if (window.release_credit(frame.limit))
    {
        enqueue(kind::application, wire::encode(wire::max_data_frame{window.limit}));
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::stream_data_blocked_frame& frame)
{
    if (stream_closed(frame.stream_id))
    {
        return;
    }
    if ((frame.stream_id & 2) && (frame.stream_id & 1) == server())
    {
        throw wire::error(5, "STREAM_DATA_BLOCKED on send-only stream");
    }
    auto stream = stream_for(frame.stream_id, true);
    if (!stream->final_size && stream->window.release_credit(frame.limit))
    {
        enqueue(kind::application, wire::encode(wire::max_stream_data_frame{frame.stream_id, stream->window.limit}));
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::streams_blocked_frame& frame)
{
    if (frame.limit > (std::uint64_t{1} << 60))
    {
        throw wire::error(7, "excessive STREAMS_BLOCKED");
    }
    credit_turn_limit = 0;
    if (frame.limit == (frame.unidirectional ? local.max_uni : local.max_bidi))
    {
        advertise_stream_credit(frame.unidirectional, true);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::new_connection_id_frame& frame)
{
    if (zero_abandoned)
    {
        return;
    }
    if (destination.empty())
    {
        throw wire::error(10, "NEW_CONNECTION_ID with zero-length CID");
    }
    retire_before = std::max(retire_before, frame.retire_prior_to);
    if (frame.sequence < retire_before || (frame.sequence <= used_peer_id && !peer_ids.contains(frame.sequence)))
    {
        retire_peer_cid(0, frame.sequence, true);
        return;
    }
    auto [it, inserted] = peer_ids.try_emplace(
        frame.sequence,
        peer_cid{
            buffer(frame.connection_id.begin(), frame.connection_id.end()),
            buffer(frame.reset_token.begin(), frame.reset_token.end()),
            {}
        }
    );
    if (!inserted && (!same(frame.connection_id, it->second.id) || !same(frame.reset_token, it->second.token)))
    {
        throw wire::error(10, "inconsistent NEW_CONNECTION_ID");
    }
    if (inserted)
    {
        for (const auto& [id, mp] : paths)
        {
            for (const auto& [seq, cid] : mp.peer_ids)
            {
                if (same(frame.connection_id, cid.id) || same(frame.reset_token, cid.token))
                {
                    throw wire::error(10, "reused QUIC CID or reset token");
                }
            }
        }
        for (const auto& [n, prior] : peer_ids)
        {
            if (n != frame.sequence && (prior.id == it->second.id || prior.token == it->second.token))
            {
                throw wire::error(10, "reused QUIC CID or reset token");
            }
        }
        it->second.reset_index = owner->register_reset(frame.reset_token, shared_from_this());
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
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::retire_connection_id_frame& frame)
{
    if (zero_abandoned)
    {
        return;
    }
    // RFC 9000, Section 19.16: retiring a sequence number never sent is a PROTOCOL_VIOLATION. A queued
    // NEW_CONNECTION_ID has not been sent; accepting it let one packet retire a chain of CIDs that each
    // retirement had just issued.
    const auto announced = id_announcements.find(frame.sequence);
    if (frame.sequence >= next_id || (announced != id_announcements.end() && !announced->second->transmitted()))
    {
        throw wire::error(10, "retired unsent QUIC CID");
    }
    if (auto it = local_ids.find(frame.sequence); it != local_ids.end())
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
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::path_challenge_frame& frame)
{
    // Answer only the last PATH_CHALLENGE of a packet. Each answer is a padded datagram, so answering every frame
    // let one packet of 130 challenges draw 130 full-size datagrams. A peer repeats a challenge left unanswered.
    context.challenge = frame;
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::path_response_frame& frame)
{
    if (context.route->path_id)
    {
        extra_response(*context.route, frame.data);
    }
    else
    {
        path_response(frame.data);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::connection_close_frame& frame)
{
    (frame.application ? peer_application_error : peer_transport_error) = frame.error;
    failure = std::make_exception_ptr(
        std::system_error(std::make_error_code(connected ? std::errc::connection_aborted : std::errc::protocol_error))
    );
    if constexpr (tracing)
    {
        finish_log("remote", "unspecified", frame.error, frame.application);
    }
    drain();
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::handshake_done_frame&)
{
    if (server())
    {
        throw wire::error(10, "client sent HANDSHAKE_DONE");
    }
    confirmed = true;
    discard(kind::handshake);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::datagram_frame& frame)
{
    if (frame.size > local.max_datagram_frame_size.value_or(0))
    {
        throw wire::error(10, "DATAGRAM exceeds advertised limit");
    }
    ++datagram_counts.received;
    const auto& config = *owner->config;
    datagram_counts.dropped_incoming +=
        datagrams
            .push(frame.data, config.max_queued_datagrams, config.max_queued_datagram_bytes, config.receive_overflow);
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::path_ack_frame& frame)
{
    // Path 0's acknowledgements arrive as ACK frames (receive_frame).
    const auto id = static_cast<std::uint32_t>(frame.path_id);
    auto it = paths.find(id);
    if (it == paths.end())
    {
        throw wire::error(10, "PATH_ACK for unknown path");
    }
    if (!it->second.abandoned)
    {
        ack<tracing>(context.level, frame.ack, context.route && context.route->path_id == id, id);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::path_abandon_frame& frame)
{
    path_abandon(frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::path_status_frame& frame)
{
    path_status(frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::path_new_connection_id_frame& frame)
{
    path_new_connection_id(frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::path_retire_connection_id_frame& frame)
{
    path_retire_connection_id(frame);
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::max_path_id_frame& frame)
{
    if (frame.maximum > UINT32_MAX || frame.maximum < remote.initial_max_path_id.value_or(0))
    {
        throw wire::error(10, "MAX_PATH_ID out of range");
    }
    peer_path_limit = std::max(peer_path_limit, static_cast<std::uint32_t>(frame.maximum));
    provision_paths();
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::paths_blocked_frame& frame)
{
    if (frame.maximum > local_path_limit)
    {
        throw wire::error(10, "path exceeds advertised limit");
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::path_cids_blocked_frame& frame)
{
    path_cids_blocked(frame);
}

// The engine tests hand a STOP_SENDING frame to the connection directly.
template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::reset_stream_at_frame& frame)
{
    // draft-ietf-quic-reliable-stream-reset-11, Section 3: only to an endpoint that advertised reset_stream_at.
    if (!local.reset_stream_at)
    {
        throw wire::error(10, "RESET_STREAM_AT without reset_stream_at");
    }
    if (!stream_closed(frame.stream_id))
    {
        receive_stream(
            frame.stream_id,
            frame.final_size,
            {},
            true,
            frame.error,
            context.level == kind::early,
            nullptr,
            frame.reliable_size
        );
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context&, const wire::ack_frequency_frame& frame)
{
    // draft-ietf-quic-ack-frequency-14, Section 4. A peer may send it only to an endpoint that advertised
    // min_ack_delay, and may not ask for a delay below it or of 2^14 ms or more.
    if (!local.min_ack_delay)
    {
        throw wire::error(10, "ACK_FREQUENCY without min_ack_delay");
    }
    if (frame.max_delay < *local.min_ack_delay || frame.max_delay >= (std::uint64_t{1} << 14) * 1000)
    {
        throw wire::error(10, "invalid QUIC Requested Max Ack Delay");
    }
    if (ack_rate.received_sequence && frame.sequence <= *ack_rate.received_sequence)
    {
        return;
    }
    ack_rate.received_sequence = frame.sequence;
    ack_rate.threshold = frame.threshold;
    ack_rate.reordering = frame.reordering;
    ack_rate.max_delay = micros(frame.max_delay);
    // A pending delayed ACK keeps its deadline unless the new delay brings it forward.
    auto& s = spaces[2];
    if (s.ack_at != never && s.eliciting)
    {
        s.ack_at = std::min(s.ack_at, now() + ack_rate.max_delay);
    }
}

template <bool tracing>
void connection_state::on_frame(frame_context& context, const wire::immediate_ack_frame&)
{
    if (!local.min_ack_delay)
    {
        throw wire::error(10, "IMMEDIATE_ACK without min_ack_delay");
    }
    context.immediate_ack = true;
}

template void connection_state::on_frame<false>(frame_context&, const wire::stop_sending_frame&);
template void connection_state::frames<false>(kind, wire::plaintext, std::size_t, path_view);
template void connection_state::frames<true>(kind, wire::plaintext, std::size_t, path_view);
} // namespace pace::quic::detail
