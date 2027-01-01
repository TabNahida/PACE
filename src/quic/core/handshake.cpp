#include "quic/core/state.hpp"
#include "quic/driver.hpp"
#include "tls/ticket_state.hpp"

#include <string>

namespace pace::quic::detail
{
namespace
{
tls::encryption_level tls_level(kind k)
{
    switch (k)
    {
        case kind::initial:
            return tls::encryption_level::initial;
        case kind::early:
            return tls::encryption_level::early_data;
        case kind::handshake:
            return tls::encryption_level::handshake;
        default:
            return tls::encryption_level::application;
    }
}
} // namespace

void connection_state::initial_keys(bytes dcid)
{
    auto& initial = key(kind::initial);
    initial.tx.emplace(wire::protection::initial(version, dcid, server(), crypto::direction::encrypt));
    initial.rx.emplace(wire::protection::initial(version, dcid, !server(), crypto::direction::decrypt));
    if (log)
    {
        log->key(kind::initial, server(), "tls");
        log->key(kind::initial, !server(), "tls");
    }
}

void connection_state::start(std::string name)
{
    source = owner->cid();
    local_ids[0] = source;
    owner->routes[source] = weak_from_this();
    if (!server())
    {
        peer_name = name;
        chosen = version = negotiated_retry ? negotiated_retry : owner->config->initial_version;
        original = destination = owner->cid();
        if (owner->config->tokens)
        {
            token = owner->config->tokens->take_token(token_key());
        }
    }
    if (owner->config->log_destination && !log)
    {
        log = qlog_trace::start(*this);
    }
    initial_keys(retry_id.empty() ? bytes(original) : bytes(retry_id));
    const auto& config = *owner->config;
    if (config.datagram_limit)
    {
        local.max_datagram_frame_size = config.datagram_limit;
    }
    local.max_data = config.connection_window;
    local.bidi_local = local.bidi_remote = local.uni = config.stream_window;
    window = {config.connection_window, config.connection_window, 0, now()};
    local.max_bidi = owner->config->initial_bidi_streams;
    local.max_uni = owner->config->initial_uni_streams;
    local.idle = static_cast<std::uint64_t>(owner->config->idle_timeout.count());
    local.grease = true;
    local.disable_migration = owner->config->disable_migration;
    local.cid_limit = 4;
    local.reset_stream_at = true;
    auto cfg = owner->config->settings;
    // Bind tickets to persistent early-data limits before adding connection-specific identifiers.
    local.chosen = version;
    auto stable = local;
    local.initial_max_path_id = owner->config->initial_max_path_id;
    // A ticket must not remember min_ack_delay (draft-ietf-quic-ack-frequency, Section 3).
    if (const auto delay = owner->config->min_ack_delay)
    {
        local.min_ack_delay = static_cast<std::uint64_t>(delay->count());
    }
    auto ticket_parameters = stable.encode();
    local.initial = source;
    local.chosen = version;
    local.versions = owner->config->versions;
    if (server())
    {
        if (owner->preferred_port && !source.empty())
        {
            local.preferred = owner->advertised;
            auto id = owner->cid();
            local.preferred->cid = id;
            local.preferred->token = owner->reset_token(id);
            local_ids.emplace(next_id++, id);
            owner->routes[id] = weak_from_this();
        }
        local.original = original;
        local.reset = owner->reset_token(source);
        if (!retry_id.empty())
        {
            local.retry = retry_id;
        }
        tls.emplace(
            tls::handshake13::server(
                std::move(cfg),
                std::move(ticket_parameters),
                [this](bytes peer_params)
                {
                    apply_parameters(peer_params);
                    return local.encode();
                },
                [this, stable]() mutable
                {
                    stable.chosen = version;
                    return stable.encode();
                }
            )
        );
    }
    else
    {
        if (cfg.resume)
        {
            auto remembered =
                wire::parameters::decode(tls::detail::ticket_access::state(*cfg.resume).peer_quic_parameters, true);
            if ((remembered.chosen ? remembered.chosen : wire::v1) != version)
            {
                cfg.resume.reset();
            }
        }
        auto ticket = cfg.resume;
        tls.emplace(tls::handshake13::client(std::move(cfg), std::move(name), local.encode()));
        submit(handshake_engine().start());
        if (handshake_engine().early_data_offered() && ticket && !early_requests.empty())
        {
            remote = wire::parameters::decode(tls::detail::ticket_access::state(*ticket).peer_quic_parameters, true);
            remote.initial_max_path_id.reset();
            // Early requests are queued whole, so each must fit the peer's credit and our own
            // send buffers, which later writes on the returned streams also count against.
            auto remaining = std::min<std::uint64_t>(
                {remote.max_data,
                 handshake_engine().early_data_limit(),
                 owner->config->connection_window - buffered_send}
            );
            for (const auto& request : early_requests)
            {
                if (request.empty()
                    || request.size()
                           > std::min<std::uint64_t>({remaining, remote.bidi_remote, owner->config->stream_window})
                    || early_stream_count >= remote.max_bidi)
                {
                    break;
                }
                if (!early_stream_count)
                {
                    install(kind::early, crypto::direction::encrypt);
                }
                remaining -= request.size();
                ++early_stream_count;
                auto s = new_stream(stream_type::bidirectional);
                bytes rest(request);
                while (!rest.empty())
                {
                    auto chunk = rest.first(std::min(segment, rest.size()));
                    send_stream(s, chunk, finish_early_requests && chunk.size() == rest.size(), kind::early);
                    rest = rest.subspan(chunk.size());
                }
                early_sent = true;
            }
        }
    }
    if (log && !server())
    {
        log->parameters(local, true);
    }
}

void connection_state::apply_parameters(bytes encoded)
{
    const auto p = wire::parameters::decode(encoded, !server());
    if (!p.initial || *p.initial != first_peer
        || (!server()
            && (!p.original || *p.original != original || (p.retry.has_value() != !retry_id.empty())
                || (p.retry && *p.retry != retry_id))))
    {
        throw wire::error(8, "QUIC handshake CID mismatch");
    }
    if (p.chosen && p.chosen != (server() ? chosen : version))
    {
        throw wire::error(0x11, "QUIC version information mismatch");
    }
    if (server() && version != owner->config->versions.front()
        && std::ranges::find(p.versions, owner->config->versions.front()) != p.versions.end())
    {
        version = owner->config->versions.front();
        auto& initial = key(kind::initial);
        if (!initial.rx)
        {
            throw std::logic_error("missing original QUIC Initial keys");
        }
        original_rx.emplace(std::move(*initial.rx));
        local.chosen = version;
        initial_keys(retry_id.empty() ? bytes(original) : bytes(retry_id));
    }
    if (!server() && ((chosen != version && !p.chosen) || (negotiated_retry && (!p.chosen || p.versions.empty()))))
    {
        throw wire::error(0x11, "missing negotiated QUIC version information");
    }
    if (!server() && negotiated_retry)
    {
        auto selected = std::find_if(
            local.versions.begin(),
            local.versions.end(),
            [&](auto v) { return v == version || std::ranges::find(p.versions, v) != p.versions.end(); }
        );
        if (selected == local.versions.end() || *selected != chosen)
        {
            throw wire::error(0x11, "QUIC version downgrade");
        }
    }
    if (!server() && early_sent && handshake_engine().early_data_accepted()
        && (p.max_data < remote.max_data || p.max_bidi < remote.max_bidi || p.bidi_remote < remote.bidi_remote
            || p.max_uni < remote.max_uni || p.uni < remote.uni || p.bidi_local < remote.bidi_local
            || p.max_datagram_frame_size.value_or(0) < remote.max_datagram_frame_size.value_or(0)
            || p.cid_limit < remote.cid_limit || (remote.reset_stream_at && !p.reset_stream_at)))
    {
        throw wire::error(10, "reduced remembered QUIC early-data limits");
    }
    if (p.initial_max_path_id && (first_peer.empty() || source.empty()))
    {
        throw wire::error(10, "multipath requires nonempty CIDs");
    }
    if (server() && !p.initial_max_path_id)
    {
        local.initial_max_path_id.reset();
    }
    peer_path_limit = p.initial_max_path_id.value_or(0);
    local_path_limit = local.initial_max_path_id.value_or(0);
    remote = p;
    if (!server() && early_sent && handshake_engine().early_data_accepted())
    {
        // 0-RTT streams took their credit from the remembered parameters, which an accepted
        // handshake may raise (RFC 9000, Section 7.4.1).
        streams.for_each(
            [&](stream_buffer& stream)
            {
                if ((stream.id & 1U) == 0)
                {
                    stream.send_limit = std::max(stream.send_limit, (stream.id & 2U) ? p.uni : p.bidi_remote);
                }
            }
        );
    }
    if (log)
    {
        log->parameters(p, false);
        if (server())
        {
            log->parameters(local, true);
        }
    }
    peer_ids[0] = {first_peer, p.reset.value_or(buffer{}), {}};
    peer_ids[0].reset_index = owner->register_reset(peer_ids[0].token, shared_from_this());
    if (p.preferred)
    {
        const auto& address = *p.preferred;
        if (first_peer.empty() || address.cid == first_peer || (p.reset && address.token == *p.reset))
        {
            throw wire::error(8, "invalid preferred address CID or reset token");
        }
        peer_ids[1] = {address.cid, address.token, owner->register_reset(address.token, shared_from_this())};
    }
    parameters_set = true;
}

void connection_state::install(kind level, crypto::direction dir)
{
    auto suite = handshake_engine().cipher_suite();
    auto secret = handshake_engine().traffic_secret(tls_level(level), dir);
    const bool sending = dir == crypto::direction::encrypt;
    auto& target = sending ? key(level).tx : key(level).rx;
    target.emplace(level == kind::early ? chosen : version, suite, dir, secret, secret);
    if (log)
    {
        log->key(level, sending == server(), "tls");
    }
    if (level == kind::application)
    {
        auto& stored = sending ? tx_secret : rx_secret;
        stored.assign(secret);
    }
}

void connection_state::submit(const tls::handshake_message& msg)
{
    auto level = msg.level == tls::encryption_level::initial     ? kind::initial
                 : msg.level == tls::encryption_level::handshake ? kind::handshake
                                                                 : kind::application;
    auto& offset = key(level).offset;
    bytes remaining = msg.data;
    while (!remaining.empty())
    {
        auto data = remaining.first(std::min(segment, remaining.size()));
        enqueue(level, wire::encode(wire::crypto_frame{offset, data}));
        offset += data.size();
        remaining = remaining.subspan(data.size());
    }
}

void connection_state::sync()
{
    if (!server() && !parameters_set)
    {
        if (auto p = handshake_engine().received_quic_parameters())
        {
            apply_parameters(*p);
        }
    }
    if (!key(kind::handshake).tx && !connected && handshake_engine().has_handshake_keys())
    {
        install(kind::handshake, crypto::direction::encrypt);
        install(kind::handshake, crypto::direction::decrypt);
        if (server() && handshake_engine().early_data_accepted())
        {
            install(kind::early, crypto::direction::decrypt);
        }
    }
    if (!key(kind::application).tx && handshake_engine().has_handshake_keys()
        && (server() || handshake_engine().connected()))
    {
        install(kind::application, crypto::direction::encrypt);
    }
    if (!connected && handshake_engine().connected())
    {
        connected = true;
        if (log && multipath())
        {
            qlog_tuple = log->assign_tuple(primary_port()->local, peer);
            log->multipath(0, "negotiated", qlog_tuple);
            log->metrics(*this, 0);
        }
        install(kind::application, crypto::direction::decrypt);
        if (server())
        {
            owner->handshake_complete(shared_from_this());
            confirmed = true;
            early_expiry = now() + 3 * pto(true);
            address_valid = true;
            enqueue(kind::application, wire::encode(wire::handshake_done_frame{}));
            enqueue(kind::application, wire::encode(wire::new_token_frame{owner->new_token(peer, version)}));
        }
        if (!server() && early_sent && !handshake_engine().early_data_accepted())
        {
            discard(kind::early);
            for (std::size_t i = 0; i < early_stream_count; ++i)
            {
                streams.erase(4 * i);
            }
            early_stream_count = 0;
            opened[0] = 0;
            total_sent = 0;
            buffered_send = 0;
            early_sent = false;
        }
        if (!server())
        {
            key(kind::early).tx.reset();
        }
        issue_spare_ids();
    }
}

void connection_state::issue_spare_ids()
{
    // Spare CIDs let the peer migrate or rotate without linking its paths, also a peer that itself uses a
    // zero-length CID (RFC 9000, Section 5.1.1). Each one the peer retires is replaced, so this is the number it
    // holds from here on.
    constexpr std::uint64_t issued_limit = 4;
    while (local_ids.size() < std::min(remote.cid_limit, issued_limit))
    {
        issue_id();
    }
    // Each multipath path addresses the peer by a CID of its own.
    if (!destination.empty() && remote.cid_limit >= 2)
    {
        provision_paths();
    }
}

void connection_state::receive_crypto(kind level, const wire::crypto_frame& f)
{
    auto& state = key(level);
    // CRYPTO data buffered per encryption level, and the largest TLS message accepted there (RFC 9000, Section 7.5
    // asks for a limit of at least 4096 bytes). The Initial level carries only a ClientHello or ServerHello, before
    // the client's address is validated: 128 KiB, the ClientHello limit of tls::inspect_client_hello and of common
    // TLS stacks. The Handshake level carries certificate chains: 2 MiB, the TLS message limit; a server takes one
    // from a client only when it asked for it, and 128 KiB of anything else, as TLS over TCP does
    // (tls::handshake13's peer_message_limit). 1-RTT carries NewSessionTicket only: 128 KiB, above the largest
    // ticket (64 KiB plus extensions).
    constexpr std::size_t hello_limit = std::size_t{128} * 1024;
    constexpr std::size_t message_limit = std::size_t{2} * 1024 * 1024;
    const auto message_limit_of = [&](unsigned type)
    {
        if (level != kind::handshake)
        {
            return hello_limit;
        }
        if (!server())
        {
            return message_limit;
        }
        return tls ? driver::peer_message_limit(*tls, type) : hello_limit;
    };
    const auto limit = message_limit_of(11);
    if (f.offset + f.data.size() > state.fragments.next + limit)
    {
        throw wire::error(0xd, "QUIC CRYPTO buffer exceeded");
    }
    // Keys for the next level: Handshake keys follow a ClientHello or ServerHello, 1-RTT keys a Finished. RFC 9001,
    // Section 4.1.3: data that TLS has not consumed at a level when it provides keys for the next one is a
    // PROTOCOL_VIOLATION, whether it holds a complete message or part of one, and so is new data arriving after.
    const auto next_keys = [&]
    { return level == kind::initial ? key(kind::handshake).rx.has_value() : level == kind::handshake && connected; };
    if (next_keys() && f.offset + f.data.size() > state.fragments.next)
    {
        throw wire::error(10, "QUIC CRYPTO data after a key change");
    }
    state.fragments.insert(f.offset, f.data);
    for (auto part = state.fragments.pop(); !part.empty(); part = state.fragments.pop())
    {
        wire::append(state.messages, part);
    }
    std::size_t used{};
    while (state.messages.size() - used >= 4)
    {
        const auto* p = state.messages.data() + used;
        const auto size = 4 + (std::size_t{as_uint(p[1])} << 16) + (std::size_t{as_uint(p[2])} << 8) + as_uint(p[3]);
        if (size > message_limit_of(as_uint(p[0])))
        {
            throw wire::error(0xd, "oversized QUIC TLS message");
        }
        if (size > state.messages.size() - used)
        {
            break;
        }
        const bool before = next_keys();
        auto flight = handshake_engine().receive(tls_level(level), {p, size});
        used += size;
        sync();
        if (!before && next_keys() && (used != state.messages.size() || !state.fragments.parts.empty()))
        {
            throw wire::error(10, "QUIC CRYPTO data left after a key change");
        }
        for (std::size_t first = 0; first < flight.size();)
        {
            auto& message = flight[first++];
            // CRYPTO transports a byte stream at each encryption level. Pack adjacent TLS
            // messages together so each lost small message does not require its own PTO.
            while (first < flight.size() && flight[first].level == message.level)
            {
                wire::append(message.data, flight[first++].data);
            }
            submit(message);
        }
    }
    state.messages.erase(state.messages.begin(), state.messages.begin() + static_cast<std::ptrdiff_t>(used));
}
} // namespace pace::quic::detail
