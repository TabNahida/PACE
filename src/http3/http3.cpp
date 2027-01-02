#include <pace/http3/protocol.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/date.hpp"
#include "http/dispatch.hpp"
#include "http/header_storage.hpp"
#include "http/multiplex_fields.hpp"
#include "http/serve_group.hpp"
#include "http3/datagram.hpp"
#include "http3/native.hpp"
#include "http3/pool.hpp"
#include "http3/serve.hpp"
#include "http3/stream_nodes.hpp"
#include "http3/stream_table.hpp"
#include "http3/webtransport.hpp"
#include "quic/driver.hpp"
#include "runtime/resource_limits.hpp"
#ifdef PACE_HAS_HTTP3
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>
#include <variant>

namespace pace::http3
{
namespace
{
namespace validation = http::multiplex_fields;
using fields = http::header_map;

void add_headers(fields& target, const fields& source, limits bounds, bool trailers = false, bool response = false)
{
    std::size_t total = 0;
    for (const auto& item : target)
    {
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        total += 32; // RFC 9114 SETTINGS_MAX_FIELD_SECTION_SIZE accounting.
        if (!validation::valid_field_value(item.value) || item.name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - item.name.size())
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        total += item.name.size() + item.value.size();
    }
    if (target.size() > bounds.max_header_fields)
    {
        throw std::invalid_argument("HTTP/3 outbound header limit");
    }
    bool dated = false;
    for (const auto& item : source)
    {
        auto name = ascii::to_lower(item.name);
        if (!validation::valid_regular_field(name, item.value) || !validation::valid_field_value(item.value)
            || (trailers && (name == "content-length" || name == "host" || name == "te")))
        {
            throw std::invalid_argument("invalid HTTP/3 header");
        }
        // The caller sends these itself; a response's Content-Type field replaces response::content_type there.
        if (!trailers && (name == "content-length" || name == "host" || name == "content-type"))
        {
            continue;
        }
        // A response carries one Date: the handler's first.
        if (response && name == "date" && std::exchange(dated, true))
        {
            continue;
        }
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        total += 32;
        if (name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - name.size()
            || target.size() >= bounds.max_header_fields)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        total += name.size() + item.value.size();
        target.push_back({std::move(name), item.value, item.never_index});
    }
}

void check_combined_headers(const fields& headers, const fields& trailers, limits bounds)
{
    std::size_t count = 0;
    std::size_t bytes = 0;
    for (const auto* group : {&headers, &trailers})
    {
        for (const auto& field : *group)
        {
            if (bounds.max_header_bytes - bytes < 32)
            {
                throw std::invalid_argument("HTTP/3 combined header/trailer limit");
            }
            bytes += 32;
            if (++count > bounds.max_header_fields || field.name.size() > bounds.max_header_bytes - bytes
                || field.value.size() > bounds.max_header_bytes - bytes - field.name.size())
            {
                throw std::invalid_argument("HTTP/3 combined header/trailer limit");
            }
            bytes += field.name.size() + field.value.size();
        }
    }
}

limits validate_limits(limits bounds)
{
    if (!bounds.max_header_bytes || bounds.max_header_bytes > std::size_t{16} * 1024 * 1024 || !bounds.max_header_fields
        || !bounds.max_concurrent_streams || bounds.max_concurrent_streams > 10000
        || !bounds.max_requests_per_connection || !bounds.max_concurrent_handlers
        || bounds.max_concurrent_handlers > 10000 || bounds.max_dynamic_table_bytes > std::size_t{1024} * 1024
        || bounds.max_qpack_blocked_streams > 10000 || bounds.abuse_window.count() <= 0
        || bounds.max_control_bytes < 256 || bounds.max_control_bytes > std::size_t{16} * 1024 * 1024)
    {
        throw std::invalid_argument("invalid HTTP/3 limits");
    }
    return bounds;
}

struct stream_state
{
    http::detail::request_delivery delivery;
    std::shared_ptr<http::stream_exchange> flow;

    struct server_state
    {
        http::request request;
        std::shared_ptr<const std::string> shared_body;
        unsigned status = 200;
    };

    struct client_state
    {
        http::response response{.content_type = {}};
        std::shared_ptr<http::pool_request> job;
        std::size_t result_index = 0, informational = 0;
    };

    std::string outgoing;
    // A stream with no outgoing trailers needs neither a header map nor
    // a dynamic allocation. Streaming bodies still charge the initial
    // field section before they know whether trailers will follow.
    std::unique_ptr<fields> trailers;
    std::size_t header_bytes = 0, header_fields = 0;
    std::size_t sent_header_bytes = 0, sent_header_fields = 0;
    std::optional<std::uint64_t> content_length;
    std::uint64_t received = 0;
    std::size_t buffered = 0;
    std::chrono::steady_clock::time_point opened{};
    bool head_request = false, connect_request = false, site_host = false;
    bool incoming_complete = false, final_status = false, supplied = false;
    bool tunnel = false, datagram_semantics = false;
    bool replied = false, no_body = false, reset_pending = false;

private:
    // Only one message is inbound. On the client the request method flags
    // suffice for interpreting the final response and any tunnel.
    using inbound = std::variant<server_state, client_state>;
    inbound message_;

public:
    explicit stream_state(bool is_server = false)
        : message_(is_server ? inbound{std::in_place_type<server_state>} : inbound{std::in_place_type<client_state>})
    {
    }

    server_state& server()
    {
        return std::get<server_state>(message_);
    }

    client_state& client()
    {
        return std::get<client_state>(message_);
    }

    http::pool_request* job() const noexcept
    {
        const auto* state = std::get_if<client_state>(&message_);
        return state ? state->job.get() : nullptr;
    }

    http::response& response()
    {
        return client().response;
    }

    void append_trailers(const fields& source, limits remaining)
    {
        if (source.empty() && !trailers)
        {
            return;
        }
        if (!trailers)
        {
            trailers = std::make_unique<fields>();
        }
        add_headers(*trailers, source, remaining, true);
    }

    void count_sent_headers(const fields& headers)
    {
        sent_header_fields = headers.size();
        for (const auto& field : headers)
        {
            sent_header_bytes += field.name.size() + field.value.size() + 32;
        }
    }

    std::string_view output_body() const noexcept
    {
        // Keep the pooled request intact for a caller retry.
        if (const auto* call = job())
        {
            return call->outgoing.body;
        }
        if (const auto* state = std::get_if<server_state>(&message_); state && outgoing.empty() && state->shared_body)
        {
            return *state->shared_body;
        }
        return outgoing;
    }

    bool can_release_response() const noexcept
    {
        return replied && incoming_complete && !flow && !job() && !connect_request && !reset_pending && !buffered
               && !delivery.get() && !trailers;
    }
};

enum class request_phase : std::uint8_t
{
    none,
    admitted,
    transport_only
};

struct transport_state
{
    quic::stream stream;
    static constexpr auto no_slot = std::numeric_limits<std::size_t>::max();
    std::size_t retirement_slot = no_slot;
    std::size_t blocked_slot = no_slot;
    std::uint64_t written = 0;
    // The send timeout: when the stream was first seen unable to send, and the bytes written by then.
    std::chrono::steady_clock::time_point stalled{};
    std::uint64_t stalled_sent = 0;
    bool read_fin = false, write_fin = false, stopped = false, stopped_input = false;
    bool waiting_for_queue = false;

    bool readable = true, writable = true;
    // The request stops occupying admission capacity before all its QUIC bytes are acknowledged.
    request_phase request = request_phase::none;

    bool blocked() const noexcept
    {
        return blocked_slot != no_slot;
    }

    explicit transport_state(quic::stream&& value)
        : stream(std::move(value))
    {
        if (stream.is_unidirectional())
        {
            writable = stream.is_local();
            readable = !writable;
        }
    }
};

// Ordinary HTTP/3 sessions offer HTTP Datagrams when QUIC negotiated DATAGRAM frames.
template <class Transport>
bool datagrams_negotiated(Transport& transport)
{
    return quic::detail::driver::datagrams_negotiated(transport);
}

// Share empty storage only. Each connection owns its live requests,
// transport handles, wire rows and the scheduler separately.
struct worker_nodes
{
    stream_nodes wire{stream_nodes::worker_limit};
    stream_nodes requests{stream_nodes::worker_limit};
    stream_nodes transports{stream_nodes::worker_limit};

    static std::shared_ptr<worker_nodes> acquire(io_context& io, bool server)
    {
        if (!server || io.profile() == resource_profile::low_memory || io_context::current() != &io)
        {
            return {};
        }
        static const auto key = std::make_shared<int>();
        return std::static_pointer_cast<worker_nodes>(
            io.local_state(key, [] { return std::make_shared<worker_nodes>(); })
        );
    }
};

// The HTTP/3 engine's handler: the application side of one connection.
struct session
{
    limits bounds;
    bool datagrams;
    std::shared_ptr<worker_nodes> nodes;
    wire::engine<session> engine;
    bool server;
    std::optional<int64_t> goaway;
    http::http_dispatch* dispatch = nullptr;
    stream_nodes request_nodes, transport_nodes;
    stream_table<stream_state> streams;
    using transport_map = stream_table<transport_state, quic::detail::driver::signal_watch>;
    transport_map transports;
    std::vector<transport_map::iterator> retiring;
    std::deque<int64_t> ready;
    std::vector<http::response> responses;
    std::exception_ptr refused;
    std::size_t accepted = 0, completed = 0, buffered = 0;
    std::size_t request_slots = 0;
    std::size_t transport_only_requests = 0;
    std::size_t peer_request_transports = 0;

    struct pending_reset
    {
        std::uint64_t code;
        bool peer_induced;
    };

    std::map<wire::stream_id, pending_reset> resets;
    std::chrono::steady_clock::time_point reset_window{};
    std::size_t reset_count = 0;
    wire::stream_id highest_accepted = -4;
    bool draining = false, goaway_queued = false, handoff = false, peer_goaway = false;
    // serve_until_handoff: the request limit was reached, and the connection drains only once no handler may still
    // mark its response as the switch (run_server), since a switch sends no GOAWAY. Until then new request streams
    // are refused as while draining, without charging the peer's reset budget.
    bool until_handoff = false, limit_reached = false;
    // Whether QUIC DATAGRAMs are read as HTTP Datagrams; a handoff leaves them to the application.
    bool read_datagrams = true;
    // A handoff: the stream of the response that switches, and whether it retired with all of it acknowledged (rather
    // than by a reset).
    std::optional<wire::stream_id> switch_stream;
    bool switch_delivered = false;
    // Server timeouts (server_options).
    std::optional<std::chrono::milliseconds> idle_timeout, request_timeout, send_timeout;
    bool request_timer_pending = false;
    std::shared_ptr<const http::connection_info> connection_info;
    transport_connection* datagram_transport = nullptr;
    wire::stream_id control_id = -1;
    std::array<char, 24> settings_prefix{};
    std::size_t settings_prefix_size = 0, settings_end = 0;
    bool settings_sent = false;
    // Transport rows are stable. A reset or handoff replaces its entry
    // with end() before erasing the row, preserving the retry order.
    std::vector<transport_map::iterator> blocked_outputs;
    // The send timeout: bytes written on all streams, and the connection's last progress while a stream waited.
    std::uint64_t written_total = 0, stalled_total = 0;
    std::chrono::steady_clock::time_point connection_stalled{};

    // WebTransport (draft-ietf-webtrans-http3): the sessions by the ID of their CONNECT stream; peer streams found
    // in this pass that belong to a session; streams of sessions whose CONNECT has not been read yet; requests
    // that wait for the client's SETTINGS (section 3.1).
    struct webtransport_stream
    {
        wire::stream_id id;
        std::uint64_t session;
        std::string prefix;
        bool fin;
    };

    struct early_stream
    {
        std::uint64_t session;
        detail::webtransport_bridge::arrival stream;
        std::chrono::steady_clock::time_point arrived = std::chrono::steady_clock::now();
    };

    // How long a stream waits for the CONNECT of its session (webtransport-go waits as long).
    static constexpr auto early_stream_age = std::chrono::seconds(5);

    std::map<std::uint64_t, std::shared_ptr<detail::webtransport_bridge>> webtransport_sessions;
    std::vector<webtransport_stream> webtransport_arrivals;
    std::vector<early_stream> early_streams;
    std::vector<wire::stream_id> awaiting_settings;
    // One past the highest client-initiated bidirectional stream ID the server has seen, and how many such streams
    // the client may open in all (QUIC MAX_STREAMS).
    std::uint64_t peer_bidi_end = 0, peer_bidi_limit = 0;

    session(io_context& io, bool is_server, limits value, bool enable_datagrams, bool enable_webtransport = false)
        : session(
              is_server,
              value,
              enable_datagrams,
              enable_webtransport,
              pace::detail::limits_for(io.profile()).http3_idle_nodes,
              worker_nodes::acquire(io, is_server)
          )
    {
    }

    session(
        bool is_server,
        limits value,
        bool enable_datagrams,
        bool enable_webtransport,
        std::size_t idle_nodes,
        std::shared_ptr<worker_nodes> cache
    )
        : bounds(validate_limits(value))
        , datagrams(enable_datagrams)
        , nodes(std::move(cache))
        , engine(is_server, bounds, *this, enable_datagrams, idle_nodes, nodes ? &nodes->wire : nullptr)
        , server(is_server)
        , request_nodes(idle_nodes)
        , transport_nodes(idle_nodes)
        , streams(nodes ? nodes->requests : request_nodes)
        , transports(nodes ? nodes->transports : transport_nodes)
    {
        if (enable_webtransport)
        {
            engine.enable_webtransport();
        }
    }

    ~session()
    {
        for (auto& [id, state] : streams)
        {
            if (state.flow && state.flow->datagrams)
            {
                state.flow->datagrams->finish();
            }
        }
        for (auto& [id, bridge] : webtransport_sessions)
        {
            bridge->detach();
        }
        for (auto& early : early_streams)
        {
            detail::webtransport_bridge::reject(early.stream.stream, webtransport_wire::session_gone);
        }
    }

    // A WebTransport session for the extended CONNECT on stream `id`, whose datagrams arrive in `inbox`.
    void open_webtransport(wire::stream_id id, http::detail::datagram_inbox& inbox)
    {
        auto bridge = std::make_shared<detail::webtransport_bridge>(
            datagram_transport->context(),
            static_cast<std::uint64_t>(id)
        );
        bridge->try_open = [this](quic::stream_type type)
        {
            return datagram_transport ? quic::detail::driver::try_open_stream(*datagram_transport, type)
                                      : std::optional<quic::stream>{};
        };
        bridge->wait_events = [this]
        {
            if (!datagram_transport)
            {
                throw std::system_error(std::make_error_code(std::errc::connection_aborted));
            }
            return quic::detail::driver::wait_events(*datagram_transport);
        };
        if (peer_goaway || draining)
        {
            bridge->draining = true;
        }
        bridge->reliable_reset = datagram_transport->reset_stream_at_supported();
        inbox.session_bridge = bridge;
        http::datagram_access::hold_capsules(inbox, webtransport_wire::session_capsule);
        const auto session = static_cast<std::uint64_t>(id);
        for (auto it = early_streams.begin(); it != early_streams.end();)
        {
            if (it->session == session)
            {
                bridge->offer(std::move(it->stream));
                it = early_streams.erase(it);
            }
            else
            {
                ++it;
            }
        }
        webtransport_sessions.insert_or_assign(session, std::move(bridge));
    }

    // The CONNECT stream of a session is gone: no stream belongs to the session any more.
    void close_webtransport(wire::stream_id id) noexcept
    {
        if (const auto found = webtransport_sessions.find(static_cast<std::uint64_t>(id));
            found != webtransport_sessions.end())
        {
            found->second->detach();
            webtransport_sessions.erase(found);
        }
    }

    void drain_webtransport()
    {
        for (auto& [id, bridge] : webtransport_sessions)
        {
            bridge->drain();
        }
    }

    // The engine found a WebTransport stream; receive() routes it once the engine call has returned.
    void on_webtransport_stream(wire::stream_id id, std::uint64_t session, std::string_view bytes, bool fin)
    {
        webtransport_arrivals.push_back({id, session, std::string(bytes), fin});
    }

    void route_webtransport(webtransport_stream arrival)
    {
        const auto it = transports.find(arrival.id);
        if (it == transports.end())
        {
            return;
        }
        detail::webtransport_bridge::arrival stream{
            std::move(it->second.stream),
            std::move(arrival.prefix),
            arrival.fin
        };
        erase_transport(it);
        engine.close(arrival.id, wire::no_error);
        if (const auto found = webtransport_sessions.find(arrival.session); found != webtransport_sessions.end())
        {
            found->second->offer(std::move(stream));
            return;
        }
        // A session whose CONNECT has not been read yet (section 4.6): buffer a bounded number of its streams. A
        // session ID beyond the client's QUIC stream limit names a CONNECT that can never arrive.
        const bool unseen = server && arrival.session / 4 < peer_bidi_limit
                            && (arrival.session >= peer_bidi_end
                                || (transports.contains(static_cast<wire::stream_id>(arrival.session))
                                    && !streams.contains(static_cast<wire::stream_id>(arrival.session))));
        if (!unseen)
        {
            detail::webtransport_bridge::reject(stream.stream, webtransport_wire::session_gone);
        }
        else if (early_streams.size() >= webtransport_wire::early_stream_limit)
        {
            detail::webtransport_bridge::reject(stream.stream, webtransport_wire::buffered_stream_rejected);
        }
        else
        {
            early_streams.push_back({arrival.session, std::move(stream)});
        }
    }

    // Early streams whose CONNECT turned out to be no WebTransport session, or was reset before its request.
    void expire_early_streams()
    {
        std::erase_if(
            early_streams,
            [this, now = std::chrono::steady_clock::now()](early_stream& early)
            {
                const auto id = static_cast<wire::stream_id>(early.session);
                if (now - early.arrived < early_stream_age
                    && (early.session >= peer_bidi_end || (transports.contains(id) && !streams.contains(id))))
                {
                    return false;
                }
                detail::webtransport_bridge::reject(early.stream.stream, webtransport_wire::session_gone);
                return true;
            }
        );
    }

    void note_settings_output(std::string_view bytes, std::uint64_t offset)
    {
        if (settings_sent)
        {
            return;
        }
        if (!settings_end)
        {
            const auto count = std::min(bytes.size(), settings_prefix.size() - settings_prefix_size);
            std::copy_n(
                bytes.begin(),
                count,
                settings_prefix.begin() + static_cast<std::ptrdiff_t>(settings_prefix_size)
            );
            settings_prefix_size += count;
            std::string_view header(settings_prefix.data(), settings_prefix_size);
            if (http::take_varint(header) && http::take_varint(header))
            {
                if (const auto length = http::take_varint(header))
                {
                    settings_end = settings_prefix_size - header.size() + static_cast<std::size_t>(*length);
                }
            }
        }
        settings_sent = settings_end && offset + bytes.size() >= settings_end;
    }

    // Ends the datagram tunnels when the connection goes away. WebTransport sessions continue until the application
    // closes them (draft-ietf-webtrans-http3 section 4.7); they learn that the connection drains.
    void stop_datagram_tunnels()
    {
        drain_webtransport();
        for (const auto& [id, state] : streams)
        {
            if (state.flow && state.flow->datagrams && state.flow->datagrams->active
                && !webtransport_sessions.contains(static_cast<std::uint64_t>(id)))
            {
                queue_reset(id, wire::request_cancelled, false);
            }
        }
    }

    void bind_datagrams(wire::stream_id id, http::detail::datagram_inbox& inbox)
    {
        if (datagrams)
        {
            inbox.quic_limit = [this, id]() -> std::optional<std::size_t>
            {
                if (!engine.datagrams() || !datagram_transport || !datagram_transport->is_open())
                {
                    return {};
                }
                const auto limit = datagram_transport->max_datagram_size();
                const auto prefix = http::varint_size(static_cast<std::uint64_t>(id) / 4);
                return limit > prefix ? limit - prefix : 0;
            };
            inbox.quic_receive_limit = [this, id]
            {
                const auto limit = quic::detail::driver::max_receive_datagram_size(*datagram_transport);
                const auto prefix = http::varint_size(static_cast<std::uint64_t>(id) / 4);
                return limit > prefix ? limit - prefix : 0;
            };
            inbox.quic_send_ceiling = [this, id]
            {
                const auto limit = quic::detail::driver::max_send_datagram_size(*datagram_transport);
                const auto prefix = http::varint_size(static_cast<std::uint64_t>(id) / 4);
                return limit > prefix ? limit - prefix : 0;
            };
            inbox.quic_wait = [this] { return quic::detail::driver::wait_events(*datagram_transport); };
            inbox.quic_send = [this, id](std::span<const std::byte> bytes)
            {
                const auto& transport = transports.at(id);
                // Delay until this side's SETTINGS and response are queued in QUIC.
                if (!settings_sent || transport.write_fin || transport.stopped || (server && !streams.at(id).replied))
                {
                    return false;
                }
                const auto quarter = static_cast<std::uint64_t>(id) / 4;
                if (datagram_transport->max_datagram_size() < http::varint_size(quarter))
                {
                    return false;
                }
                std::string packet;
                http::append_varint(packet, quarter);
                if (!bytes.empty())
                {
                    packet.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                }
                try
                {
                    datagram_transport->send_datagram(as_bytes(packet));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::no_buffer_space)
                    {
                        return false;
                    }
                    throw;
                }
                return true;
            };
        }
    }

    // Reads the QUIC DATAGRAMs that have arrived. receive() calls this twice. First, before the pass's stream input:
    // a datagram can arrive together with its stream's reset or FIN, or the connection's close, which ends the
    // stream's tunnel in that pass, and it must reach the tunnel first. That call keeps in `deferred` each datagram
    // whose stream cannot take it yet. Last, after the stream input, which may have opened that stream.
    bool receive_datagrams(std::vector<std::vector<std::byte>>* deferred = nullptr)
    {
        // A QUIC DATAGRAM is an HTTP Datagram only once both ends have negotiated them (SETTINGS_H3_DATAGRAM). Until
        // the peer's SETTINGS arrive, and for a handoff, they stay in the connection's queue; SETTINGS without
        // H3_DATAGRAM drop them, so that they do not stay pinned there.
        if (!read_datagrams)
        {
            return false;
        }
        if (!engine.datagrams())
        {
            bool dropped = false;
            for (unsigned batch = 0; engine.settings_received() && batch < 64; ++batch)
            {
                if (!quic::detail::driver::try_receive_datagram(*datagram_transport))
                {
                    break;
                }
                dropped = true;
            }
            return dropped;
        }
        bool progress = false;
        for (unsigned batch = 0; batch < 64; ++batch)
        {
            auto bytes = quic::detail::driver::try_receive_datagram(*datagram_transport);
            if (!bytes)
            {
                break;
            }
            progress = true;
            if (!deliver_datagram(*bytes, deferred != nullptr))
            {
                deferred->push_back(std::move(*bytes));
            }
        }
        return progress;
    }

    // When the connection has ended, the datagrams that arrived before its close but were not read yet, for the
    // tunnels that can still take them: run_server's wait for events can fail before receive() reads them.
    void receive_last_datagrams() noexcept
    {
        if (!datagram_transport)
        {
            return;
        }
        try
        {
            std::vector<std::vector<std::byte>> unready;
            while (receive_datagrams(&unready))
            {
                unready.clear();
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the connection has already failed
        {
        }
    }

    // Delivers or discards one QUIC DATAGRAM. With `only_ready`, returns false instead of acting when its stream's
    // tunnel cannot take it now.
    bool deliver_datagram(std::span<const std::byte> bytes, bool only_ready = false)
    {
        if (!engine.datagrams())
        {
            return !only_ready;
        }
        const auto header = wire::parse_datagram({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        if (!header)
        {
            throw wire::connection_error(wire::datagram_error, "invalid HTTP/3 Datagram Quarter Stream ID");
        }
        const auto found = streams.find(header->stream);
        if (found == streams.end() || found->second.incoming_complete || found->second.reset_pending)
        {
            return !only_ready;
        }
        const auto& stream = found->second;
        auto* inbox = stream.flow ? stream.flow->datagrams.get() : nullptr;
        if (!stream.datagram_semantics && !(stream.flow && stream.flow->datagram_protocol))
        {
            if (only_ready)
            {
                return false;
            }
            queue_reset(header->stream, wire::datagram_error, true);
        }
        else if (inbox && inbox->active && !inbox->ended && (server || stream.tunnel))
        {
            inbox->deliver(as_bytes(header->payload));
        }
        else
        {
            return !only_ready;
        }
        return true;
    }

    session(const session&) = delete;
    session& operator=(const session&) = delete;

    void charge_reset()
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - reset_window >= bounds.abuse_window)
        {
            reset_window = now;
            reset_count = 0;
        }
        if (reset_count == bounds.max_resets_per_window)
        {
            throw wire::connection_error(wire::excessive_load, "HTTP/3 peer reset limit");
        }
        ++reset_count;
    }

    std::atomic<std::uint64_t>* parse_errors = nullptr;

    // A stream error the engine found.
    void on_reset(wire::stream_id id, std::uint64_t code)
    {
        queue_reset(id, code, code != wire::internal_error);
    }

    void queue_reset(wire::stream_id id, std::uint64_t code, bool peer_induced)
    {
        if (resets.try_emplace(id, pending_reset{code, peer_induced}).second)
        {
            if (parse_errors && peer_induced
                && (code == wire::message_error || code == wire::frame_unexpected || code == wire::frame_error
                    || code == wire::excessive_load))
            {
                parse_errors->fetch_add(1, std::memory_order_relaxed);
            }
            if (auto found = streams.find(id); found != streams.end())
            {
                found->second.reset_pending = true;
            }
        }
    }

    void charge_fields(stream_state& state, const http::header_field& field) const
    {
        if (bounds.max_header_bytes - state.header_bytes < 32
            || field.name.size() > bounds.max_header_bytes - state.header_bytes - 32
            || field.value.size() > bounds.max_header_bytes - state.header_bytes - 32 - field.name.size()
            || state.header_fields == bounds.max_header_fields)
        {
            throw wire::stream_error{wire::excessive_load};
        }
        state.header_bytes += field.name.size() + field.value.size() + 32;
        ++state.header_fields;
    }

    struct regular_fields
    {
        std::string_view host;
        std::optional<std::uint64_t> length;
        bool never_index_host = false, cookies = false;

        void check(const http::header_field& field, bool server, bool trailers)
        {
            const auto& [name, value, never_index] = field;
            if (name == "host")
            {
                if (trailers || !host.empty() || !validation::valid_authority_field(value))
                {
                    throw wire::stream_error{wire::message_error};
                }
                host = value;
                never_index_host = never_index_host || never_index;
                return;
            }
            cookies = cookies || name == "cookie";
            if (!validation::valid_field_value(value) || !validation::valid_regular_field(name, value)
                || (name == "te" && (!server || trailers)))
            {
                throw wire::stream_error{wire::message_error};
            }
            if (name == "content-length")
            {
                std::uint64_t parsed = 0;
                const auto* end = value.data() + value.size();
                const auto result = std::from_chars(value.data(), end, parsed);
                if (trailers || result.ec != std::errc{} || result.ptr != end || (length && *length != parsed))
                {
                    throw wire::stream_error{wire::message_error};
                }
                length = parsed;
            }
        }
    };

    void decode_request(stream_state& state, wire::decoded_request& head)
    {
        if (head.invalid)
        {
            throw wire::stream_error{wire::message_error};
        }
        state.header_fields = head.count;
        state.header_bytes = head.bytes;
        auto& block = head.fields;
        regular_fields regular;
        for (const auto& field : head.unchecked())
        {
            regular.check(field, true, false);
        }
        auto& [method, scheme, authority, path, protocol] = head.pseudo;
        // decoded_request has checked each pseudo-field's own grammar.
        // Presence and relationships between fields are known only here.
        constexpr unsigned protocol_bit = 1U << wire::pseudo_index(":protocol");
        constexpr unsigned scheme_path = (1U << wire::pseudo_index(":scheme")) | (1U << wire::pseudo_index(":path"));
        const unsigned seen = head.seen;
        const bool regular_connect = method == "CONNECT" && !(seen & protocol_bit);
        if (method.empty() || (!authority.empty() && !regular.host.empty() && !ascii::iequals(authority, regular.host))
            || (regular_connect ? (authority.empty() || (seen & scheme_path))
                                : (scheme.empty() || path.empty() || (path == "*" && method != "OPTIONS")
                                   || (authority.empty() && regular.host.empty())))
            || ((seen & protocol_bit) && (method != "CONNECT" || authority.empty()))
            || (method == "CONNECT" && regular.length))
        {
            throw wire::stream_error{wire::message_error};
        }
        state.head_request = method == "HEAD";
        state.connect_request = method == "CONNECT";
        state.site_host = head.site_host && !state.connect_request && regular.host.empty();
        auto& request = state.server().request;
        request.method = std::move(method);
        request.target = regular_connect ? std::string(authority) : std::move(path);
        if (regular_connect)
        {
            request.form = http::target_form::authority;
        }
        else if (request.target == "*")
        {
            request.form = http::target_form::asterisk;
        }
        request.connect_protocol = std::move(protocol);
        request.version = "HTTP/3";
        request.connection = connection_info;
        if (scheme == "http")
        {
            auto info = std::make_shared<http::connection_info>(
                connection_info ? *connection_info : http::connection_info{.secure = true}
            );
            info->authority_default_port = 80;
            request.connection = std::move(info);
        }
        if (!authority.empty())
        {
            if (!regular.host.empty())
            {
                block.erase_if([](const auto& field) { return field.name == "host"; });
            }
            block.push_back({"host", std::move(authority), head.never_index_host || regular.never_index_host});
        }
        request.headers = std::move(block);
        if (regular.cookies)
        {
            http::join_cookie_fields(request.headers);
        }
        state.content_length = regular.length;
    }

    void decode_head(stream_state& state, fields&& block, bool trailers)
    {
        std::string_view status;
        regular_fields regular;
        bool saw_regular = false;
        for (const auto& field : block)
        {
            charge_fields(state, field);
            if (field.name.starts_with(':'))
            {
                // A response permits exactly one :status and no other pseudo-fields.
                // Reject even an empty first value before testing for a duplicate.
                if (trailers || saw_regular || !status.empty() || field.name != ":status" || field.value.size() != 3
                    || !validation::valid_field_value(field.value))
                {
                    throw wire::stream_error{wire::message_error};
                }
                status = field.value;
            }
            else
            {
                saw_regular = true;
                regular.check(field, false, trailers);
            }
        }
        if (trailers)
        {
            if (state.content_length && state.received != *state.content_length)
            {
                throw wire::stream_error{wire::message_error};
            }
            (state.flow ? state.flow->trailers
             : server   ? state.server().request.trailers
                        : state.response().trailers) = std::move(block);
            return;
        }
        auto length = regular.length;
        unsigned code = 0;
        if (status.empty())
        {
            throw wire::stream_error{wire::message_error};
        }
        const auto parsed = std::from_chars(status.data(), status.data() + status.size(), code);
        if (parsed.ec != std::errc{} || parsed.ptr != status.data() + status.size() || code < 100 || code > 599
            || code == 101 || (length && (code < 200 || code == 204)))
        {
            throw wire::stream_error{wire::message_error};
        }
        if (code == 205 && length.value_or(0))
        {
            throw wire::stream_error{wire::message_error};
        }
        if (code < 200)
        {
            if (state.client().informational++ >= bounds.max_informational_responses)
            {
                throw wire::stream_error{wire::excessive_load};
            }
            if (auto* job = state.job(); job && job->informational)
            {
                block.erase_if([](const auto& field) { return field.name.starts_with(':'); });
                http::response head{
                    .status = code,
                    .body = {},
                    .content_type = {},
                    .headers = std::move(block),
                    .version = "HTTP/3"
                };
                if (!job->report_informational(head))
                {
                    throw wire::stream_error{wire::excessive_load};
                }
            }
            return;
        }
        if (auto* job = state.job())
        {
            job->finish_informational();
        }
        auto& response = state.response();
        response.status = code;
        response.version = "HTTP/3";
        state.final_status = true;
        const bool tunnel = state.connect_request && code < 300;
        state.no_body = !tunnel && (state.head_request || code == 204 || code == 205 || code == 304);
        if (state.no_body && code != 204 && code != 205)
        {
            response.representation_length = length;
        }
        if (tunnel && length)
        {
            throw wire::stream_error{wire::message_error};
        }
        if (tunnel || state.no_body)
        {
            length.reset();
        }
        block.erase_if([](const auto& field) { return field.name.starts_with(':'); });
        // A received response carries Content-Type only in response::content_type.
        if (const auto* field = block.find(http::header_names::content_type); field != block.end())
        {
            response.content_type = field->value;
            block.erase_if([](const auto& item) { return ascii::iequals(item.name, "content-type"); });
        }
        response.headers = std::move(block);
        state.content_length = length;
    }

    void on_request(wire::stream_id id, wire::decoded_request& head)
    {
        if (resets.contains(id))
        {
            return;
        }
        if (accepted >= bounds.max_requests_per_connection || request_slots >= bounds.max_concurrent_streams)
        {
            throw wire::stream_error{wire::request_rejected};
        }
        if (draining && !webtransport_sessions.empty())
        {
            // Stream openings were left alone for the sessions' streams; a request after GOAWAY is refused.
            throw wire::stream_error{wire::request_rejected};
        }
        auto& stream = streams.try_emplace(id, true).first->second;
        // A FIN exactly after these HEADERS finishes the request in
        // this engine call. A trailer or a blocked field section may not.
        if (request_timeout && !head.ends_stream)
        {
            stream.opened = std::chrono::steady_clock::now();
            request_timer_pending = true;
        }
        transport_at(id)->second.request = request_phase::admitted;
        ++request_slots;
        decode_request(stream, head);
        auto& request = stream.server().request;
        const bool webtransport =
            engine.webtransport() && stream.connect_request && webtransport_wire::is_protocol(request.connect_protocol);
        if (webtransport && !webtransport_sessions.empty())
        {
            // Without WebTransport flow control a connection carries one session (draft 17 section 4.1).
            throw wire::stream_error{wire::request_rejected};
        }
        // A WebTransport client may send datagrams before the session is accepted; they are dropped, not an error.
        stream.datagram_semantics = request.connect_protocol == "connect-udp" || webtransport;
        ++accepted;
        highest_accepted = std::max(id, highest_accepted);
        if (!handoff && accepted == bounds.max_requests_per_connection)
        {
            if (until_handoff)
            {
                limit_reached = true;
            }
            else
            {
                draining = true;
            }
        }
        if (dispatch)
        {
            stream.flow = dispatch->select(request, bounds.max_streamed_body_bytes, bounds.max_body_bytes);
            if (stream.flow)
            {
                if (!request.connect_protocol.empty())
                {
                    stream.flow->datagrams = std::make_shared<http::detail::datagram_inbox>(dispatch->io);
                    stream.flow->datagrams->on_accept = [flow = stream.flow.get()]
                    {
                        auto input = std::exchange(flow->input, {});
                        flow->credit += input.size();
                        flow->datagrams->feed(input);
                        // The handler may run after the peer already ended its request stream.
                        if (flow->eof)
                        {
                            flow->datagrams->end_input();
                        }
                    };
                    bind_datagrams(id, *stream.flow->datagrams);
                    if (webtransport)
                    {
                        open_webtransport(id, *stream.flow->datagrams);
                    }
                }
                // The server processes no WebTransport request before the client's SETTINGS (section 3.1).
                if (webtransport && !engine.settings_received())
                {
                    awaiting_settings.push_back(id);
                }
                else
                {
                    ready.push_back(id);
                }
            }
        }
        if (server && webtransport && !webtransport_sessions.contains(static_cast<std::uint64_t>(id)))
        {
            // No streaming handler takes the session: its early streams are gone.
            expire_early_streams();
        }
    }

    void on_headers(wire::stream_id id, fields&& block, bool trailers)
    {
        if (resets.contains(id))
        {
            return;
        }
        auto& stream = streams.at(id);
        decode_head(stream, std::move(block), trailers);
        if (!trailers && stream.final_status && stream.flow)
        {
            if (stream.connect_request && stream.response().status < 300)
            {
                stream.tunnel = true;
                engine.establish_tunnel(id);
            }
            auto& response_head = stream.flow->response_head;
            if (response_head)
            {
                auto& channel = *response_head;
                if (stream.connect_request && stream.response().status < 300)
                {
                    stream.flow->accept_tunnel();
                    if (stream.flow->datagrams)
                    {
                        stream.flow->datagrams->active = true;
                    }
                }
                if (channel.try_send(http::response(stream.response())) != send_status::sent)
                {
                    throw wire::stream_error{wire::excessive_load};
                }
            }
        }
    }

    std::size_t on_data(wire::stream_id id, std::string_view bytes)
    {
        if (resets.contains(id))
        {
            return 0;
        }
        auto& state = streams.at(id);
        if (state.no_body || (state.content_length && bytes.size() > *state.content_length - state.received))
        {
            throw wire::stream_error{wire::message_error};
        }
        state.received += bytes.size();
        if (auto* observation = state.delivery.get())
        {
            observation->received = state.received;
        }
        if (state.flow && state.flow->datagrams)
        {
            if (state.flow->datagrams->active)
            {
                try
                {
                    state.flow->datagrams->feed(bytes);
                }
                catch (const http::capsule_error&)
                {
                    throw wire::stream_error{wire::message_error};
                }
                return bytes.size();
            }
            if (!server)
            {
                // A failed CONNECT response can carry ordinary HTTP content. open_datagrams reports its status.
                return bytes.size();
            }
        }
        if (state.flow)
        {
            if (!state.flow->accepts(bytes.size()))
            {
                throw wire::stream_error{wire::excessive_load};
            }
            state.flow->append(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
            return 0;
        }
        auto& body = server ? state.server().request.body : state.response().body;
        if (bytes.size() > bounds.max_body_bytes - body.size()
            || bytes.size() > bounds.max_buffered_body_bytes - buffered)
        {
            throw wire::stream_error{wire::excessive_load};
        }
        body.append(bytes);
        state.buffered += bytes.size();
        buffered += bytes.size();
        return bytes.size();
    }

    void on_end_stream(wire::stream_id id)
    {
        if (resets.contains(id))
        {
            return;
        }
        auto& state = streams.at(id);
        if ((!server && !state.final_status) || (state.content_length && state.received != *state.content_length))
        {
            throw wire::stream_error{wire::message_error};
        }
        state.incoming_complete = true;
        if (state.flow)
        {
            try
            {
                state.flow->end_input();
            }
            catch (const http::protocol_error&)
            {
                throw wire::stream_error{wire::message_error};
            }
        }
        else if (server)
        {
            ready.push_back(id);
        }
        else if (!state.job())
        {
            responses.at(state.client().result_index) = std::move(state.response());
            state.buffered = 0; // The batch result is still resident until the call completes.
            ++completed;
        }
        else if (state.output_body().empty() && !state.trailers)
        {
            // There is no upload to finish. The driver still owns the stream
            // and waits for send completion before closing the connection.
            state.job()->complete(std::move(state.response()));
            buffered -= std::exchange(state.buffered, 0);
        }
    }

    void on_output_consumed(wire::stream_id id, std::size_t bytes)
    {
        auto found = streams.find(id);
        if (found != streams.end() && found->second.flow && found->second.flow->offset)
        {
            auto& flow = *found->second.flow;
            if (bytes > flow.offset)
            {
                throw http::protocol_error("HTTP/3 acknowledged more body than supplied");
            }
            flow.offset -= bytes;
            if (!flow.offset)
            {
                flow.release_output();
            }
        }
    }

    void on_goaway(wire::stream_id id)
    {
        peer_goaway = true;
        if (!server)
        {
            goaway = id;
        }
    }

    void on_credit(wire::stream_id id, std::size_t bytes)
    {
        credit(id, bytes);
    }

    // Returns consumed stream bytes to the peer's flow-control credit.
    void credit(wire::stream_id id, std::size_t bytes)
    {
        const auto found = transports.find(id);
        if (bytes && found != transports.end())
        {
            quic::detail::driver::credit(found->second.stream, bytes);
        }
    }

    transport_map::iterator transport_at(wire::stream_id id)
    {
        const auto it = transports.find(id);
        if (it == transports.end())
        {
            throw std::out_of_range("unknown HTTP/3 transport stream");
        }
        return it;
    }

    void consider_retirement(transport_map::iterator it)
    {
        auto& transport = it->second;
        if (transport.retirement_slot == transport_state::no_slot && transport.read_fin
            && (transport.write_fin || transport.stopped || !transport.writable))
        {
            retiring.push_back(it);
            transport.retirement_slot = retiring.size() - 1;
        }
    }

    quic::detail::driver::input_status inspect_transport(transport_map::iterator it, bool probe_readable)
    {
        const auto& stream = it->second.stream;
        const auto status = probe_readable ? quic::detail::driver::inspect_input(stream)
                                           : quic::detail::driver::inspect_signals(stream);
        if (status.write_fin_acked)
        {
            // Reuse the required RESET_STREAM / STOP_SENDING check, including during handoff.
            // retire_streams still waits for the contiguous ACK prefix and any blocked QPACK input.
            consider_retirement(it);
        }
        return status;
    }

    bool release_request_slot(transport_state& transport)
    {
        if (transport.request != request_phase::admitted)
        {
            return false;
        }
        transport.request = request_phase::none;
        --request_slots;
        return true;
    }

    void erase_transport(transport_map::iterator it)
    {
        if (it->second.request == request_phase::transport_only)
        {
            --transport_only_requests;
        }
        else
        {
            release_request_slot(it->second);
        }
        if (it->second.blocked())
        {
            blocked_outputs[it->second.blocked_slot] = transports.end();
        }
        const auto slot = it->second.retirement_slot;
        if (slot != transport_state::no_slot)
        {
            retiring[slot] = retiring.back();
            retiring[slot]->second.retirement_slot = slot;
            retiring.pop_back();
        }
        if (server && !(it->first & 2))
        {
            --peer_request_transports;
        }
        transports.erase(it);
    }

    void reset(
        wire::stream_id id,
        std::uint64_t code,
        const char* message,
        bool peer_induced = false,
        bool refusal = false
    )
    {
        if (peer_induced)
        {
            charge_reset();
        }
        if (auto found = streams.find(id); found != streams.end())
        {
            auto& state = found->second;
            buffered -= state.buffered;
            if (dispatch)
            {
                dispatch->cancel(id);
            }
            const bool refused_request = !server && (refusal || code == wire::request_rejected) && !state.final_status;
            std::exception_ptr failure;
            if (refused_request)
            {
                failure = std::make_exception_ptr(http::request_refused(message));
            }
            else if (code == wire::excessive_load)
            {
                failure = std::make_exception_ptr(http::protocol_error(std::errc::message_size, message));
            }
            else
            {
                failure = std::make_exception_ptr(http::stream_failure(message));
            }
            if (state.flow)
            {
                state.flow->failure = failure;
                state.flow->close();
            }
            if (auto* job = state.job(); !server && job && !job->done)
            {
                if (refused_request && !goaway && !state.flow)
                {
                    job->refuse(failure);
                }
                else
                {
                    job->fail(failure);
                }
            }
            else if (!server && !job)
            {
                refused = failure;
                if (!state.incoming_complete)
                {
                    ++completed;
                }
            }
        }
        if (const auto found = transports.find(id); found != transports.end())
        {
            found->second.stream.reset(code);
            erase_transport(found);
        }
        engine.close(id, code);
        std::erase(ready, id);
        std::erase(awaiting_settings, id);
        streams.erase(id);
        close_webtransport(id);
    }

    void stop_upload(wire::stream_id id)
    {
        const auto it = transport_at(id);
        auto& transport = it->second;
        if (!transport.read_fin && quic::detail::driver::stop_read(transport.stream, wire::no_error))
        {
            transport.read_fin = transport.stopped_input = true;
            consider_retirement(it);
        }
    }

    bool process_resets()
    {
        const bool progress = !resets.empty();
        while (!resets.empty())
        {
            auto entry = resets.extract(resets.begin());
            const auto [code, peer_induced] = entry.mapped();
            if ((entry.key() & 2) && code != wire::stream_creation_error)
            {
                throw wire::connection_error(code, "HTTP/3 unidirectional stream failure");
            }
            reset(
                entry.key(),
                !server && code == wire::request_rejected ? wire::request_cancelled : code,
                "HTTP/3 request stream rejected or malformed",
                peer_induced,
                !server && code == wire::request_rejected
            );
        }
        return progress;
    }

    void refuse_after_goaway(int64_t first_refused)
    {
        for (auto it = streams.lower_bound(first_refused); it != streams.end();)
        {
            const auto& [id, state] = *it++;
            if (!state.incoming_complete)
            {
                reset(id, wire::request_cancelled, "HTTP/3 request refused by GOAWAY", false, true);
            }
        }
    }

    wire::body_chunk provide(wire::stream_id id)
    {
        auto& state = streams.at(id);
        if (state.reset_pending)
        {
            return {};
        }
        if (state.flow && state.flow->started)
        {
            auto& flow = *state.flow;
            if (flow.write_finished)
            {
                if (state.tunnel && !flow.outgoing_trailers.empty())
                {
                    queue_reset(id, wire::frame_unexpected, false);
                    return {};
                }
                try
                {
                    auto remaining = bounds;
                    remaining.max_header_bytes -= state.sent_header_bytes;
                    remaining.max_header_fields -= state.sent_header_fields;
                    state.append_trailers(flow.outgoing_trailers, remaining);
                }
                catch (const std::exception&)
                {
                    queue_reset(id, wire::message_error, false);
                    return {};
                }
                return {{}, state.trailers.get(), true};
            }
            if (flow.output.empty() || flow.offset)
            {
                flow.deferred = true;
                return {};
            }
            flow.offset = flow.output.size();
            return {flow.output, nullptr, false, true};
        }
        if (state.supplied)
        {
            return {{}, nullptr, true};
        }
        state.supplied = true;
        const auto body = state.output_body();
        // A DATA frame of this size uses a one-byte type and a four-byte length.
        const bool large_frames = server && body.size() >= wire::detail::fair_interval
                                  && quic::detail::driver::fits_stream_pair(
                                      transport_at(id)->second.stream,
                                      wire::detail::large_data_chunk_size + 5
                                  );
        const auto* backing =
            server && state.outgoing.empty() && state.server().shared_body ? &state.server().shared_body : nullptr;
        return {body, state.trailers.get(), true, false, large_frames, backing};
    }

    void bind_control(control_streams& controls)
    {
        std::array<int64_t, 3> ids{};
        for (std::size_t i = 0; i < ids.size(); ++i)
        {
            ids[i] = static_cast<int64_t>(controls[i].id());
            transports.try_emplace(ids[i], std::move(controls[i]));
        }
        control_id = ids.front();
        engine.bind(ids);
    }

    task<void> initialize(transport_connection& connection)
    {
        auto controls = co_await open_streams(connection);
        bind_control(controls);
    }

    static task<control_streams> open_streams(transport_connection& connection)
    {
        auto control = co_await connection.open_stream(quic::stream_type::unidirectional);
        auto encoder = co_await connection.open_stream(quic::stream_type::unidirectional);
        auto decoder = co_await connection.open_stream(quic::stream_type::unidirectional);
        co_return control_streams{std::move(control), std::move(encoder), std::move(decoder)};
    }

    void validate_batch(const std::string& authority, const std::vector<http::request>& requests)
    {
        if (!validation::valid_authority(authority))
        {
            throw std::invalid_argument("HTTP/3 requires an authority");
        }
        if (requests.empty() || requests.size() > bounds.max_concurrent_streams
            || requests.size() > bounds.max_requests_per_connection)
        {
            throw std::invalid_argument("HTTP/3 batch exceeds configured stream limit");
        }
        for (const auto& request : requests)
        {
            (void)request_headers(authority, request);
        }
    }

    fields request_headers(
        const std::string& authority,
        const http::request& request,
        const http::stream_exchange* flow = nullptr
    )
    {
        const bool connect = request.method == "CONNECT";
        const bool extended = !request.connect_protocol.empty();
        if (!validation::valid_authority(authority) || !validation::valid_token(request.method)
            || (connect && (!flow || flow->declared || !request.body.empty()))
            || (extended && (!connect || !validation::valid_token(request.connect_protocol)))
            || ((!connect || extended) && !validation::valid_path(request.target, request.method))
            || (connect && !extended && !request.target.empty() && !validation::valid_authority(request.target)))
        {
            throw std::invalid_argument("invalid HTTP/3 request");
        }
        fields headers{{":method", request.method}};
        if (connect && !extended)
        {
            headers.push_back({":authority", request.target.empty() ? authority : request.target});
        }
        else
        {
            headers.push_back({":scheme", "https"});
            headers.push_back({":authority", authority});
            headers.push_back({":path", request.target});
        }
        if (extended)
        {
            headers.push_back({":protocol", request.connect_protocol});
        }
        const auto length = flow ? flow->declared : std::optional(request.body.size());
        if (length)
        {
            headers.push_back({"content-length", std::to_string(*length)});
        }
        for (const auto& h : request.headers)
        {
            if (ascii::to_lower(h.name) == "content-type")
            {
                headers.push_back({"content-type", h.value, h.never_index});
            }
        }
        add_headers(headers, request.headers, bounds);
        fields trailers;
        add_headers(trailers, request.trailers, bounds, true);
        check_combined_headers(headers, trailers, bounds);
        return headers;
    }

    bool submit(
        transport_connection& connection,
        const std::string& authority,
        std::vector<http::request>& requests,
        std::size_t& next
    )
    {
        bool progress = false;
        for (; next < requests.size(); ++next)
        {
            auto stream = pace::quic::detail::driver::try_open_stream(connection);
            if (!stream)
            {
                break;
            }
            progress = true;
            submit_stream(std::move(*stream), request_headers(authority, requests[next]), requests[next], next, {});
        }
        return progress;
    }

    void submit_stream(
        quic::stream stream,
        fields headers,
        http::request& request,
        std::size_t index,
        const std::shared_ptr<http::pool_request>& job
    )
    {
        const auto id = static_cast<int64_t>(stream.id());
        transports.try_emplace(id, std::move(stream));
        auto& state = streams[id];
        state.client().result_index = index;
        state.client().job = job;
        state.flow = job ? job->flow : nullptr;
        state.head_request = request.method == "HEAD";
        state.connect_request = request.method == "CONNECT";
        state.datagram_semantics = request.connect_protocol == "connect-udp";
        if (state.flow && state.flow->datagrams)
        {
            state.datagram_semantics = true;
            bind_datagrams(id, *state.flow->datagrams);
            if (engine.webtransport() && webtransport_wire::is_protocol(request.connect_protocol))
            {
                open_webtransport(id, *state.flow->datagrams);
            }
        }
        if (!job)
        {
            state.outgoing = std::move(request.body);
        }
        state.append_trailers(request.trailers, bounds);
        if (state.flow)
        {
            state.count_sent_headers(headers);
        }
        engine.submit(id, headers, state.flow || !state.output_body().empty() || state.trailers);
        if (const auto* field = headers.find("priority"); field != headers.end())
        {
            engine.submit_priority(id, field->value);
        }
    }

    void inform(wire::stream_id id, const http::response& result)
    {
        fields headers{{":status", std::to_string(result.status)}};
        add_headers(headers, result.headers, bounds);
        check_combined_headers(headers, {}, bounds);
        engine.submit_informational(id, headers);
    }

    void submit_response(wire::stream_id id, stream_state& state, http::response& result, bool streaming)
    {
        // Keep streams with application callbacks or response observation
        // on the general path so their header and body boundaries stay distinct.
        if (!streaming && !state.flow && !state.head_request && !state.connect_request && !state.delivery.get()
            && !state.reset_pending && !state.supplied && !result.body.empty() && !result.shared_body
            && result.headers.empty() && result.trailers.empty()
            && engine.try_buffered(
                id,
                result.status,
                result.content_type,
                http::date_field::value(),
                result.body,
                state.outgoing
            ))
        {
            state.server().status = result.status;
            state.supplied = true;
            state.replied = true;
            return;
        }
        if (result.status < 200 || result.status > 599 || !validation::valid_field_value(result.content_type))
        {
            throw std::invalid_argument("invalid HTTP/3 response");
        }
        state.server().status = result.status;
        const bool tunnel = state.connect_request && result.status < 300;
        const bool no_body =
            !tunnel && (state.head_request || result.status == 204 || result.status == 205 || result.status == 304);
        if (tunnel)
        {
            state.tunnel = true;
            engine.establish_tunnel(id);
            if (state.flow)
            {
                state.flow->accept_tunnel();
            }
            if (!result.trailers.empty())
            {
                throw wire::stream_error{wire::frame_unexpected};
            }
        }
        wire::response_head head{result.status, {}, {}};
        const auto length = streaming ? state.flow->declared : std::optional(result.body_view().size());
        if (!tunnel && (state.head_request || result.status == 304) && result.status != 204 && result.status != 205
            && result.representation_length)
        {
            head.length = result.representation_length;
        }
        else if (!tunnel && result.status != 204 && result.status != 304 && (length || result.status == 205))
        {
            head.length = result.status == 205 ? 0 : length.value_or(0);
        }
        if (result.status != 204)
        {
            head.content_type = std::move(result.content_type);
        }
        // A tunnel is not a message of this server; a handler's own Date is sent as it is.
        bool dated = tunnel;
        bool type_overridden = false;
        for (const auto& field : result.headers)
        {
            if (field.name.size() == 4 && ascii::iequals(field.name, "date"))
            {
                dated = true;
            }
            else if (field.name.size() == 12 && ascii::iequals(field.name, "content-type") && !type_overridden)
            {
                // A Content-Type among the header fields replaces response::content_type; only the first is sent.
                type_overridden = true;
                head.content_type = result.status == 204 ? std::string{} : field.value;
            }
        }
        if (!dated)
        {
            std::ranges::copy(http::date_field::value(), head.date.begin());
        }
        if (!no_body)
        {
            state.outgoing = std::move(result.body);
            state.server().shared_body = std::move(result.shared_body);
        }
        if (auto* observation = state.delivery.get())
        {
            observation->outcome.status = result.status;
            observation->pending_informational = engine.pending_framing(id);
            if (tunnel)
            {
                observation->tunnel = true;
            }
        }
        if (!streaming && result.headers.empty() && result.trailers.empty())
        {
            engine.submit_generated(id, head, !state.output_body().empty());
            state.replied = true;
            return;
        }
        if (!streaming && !tunnel && !no_body && state.server().shared_body && state.outgoing.empty()
            && !type_overridden && result.headers.size() <= 8 && result.trailers.empty())
        {
            engine.submit_generated(
                id,
                head,
                !state.output_body().empty(),
                &result.headers,
                [&](fields& headers) { add_headers(headers, result.headers, bounds, false, true); }
            );
            // The encoder owns any cached metadata. Return the media type
            // allocation with the other reusable fields to the dispatcher.
            if (head.content_type.capacity() > result.content_type.capacity())
            {
                result.content_type.swap(head.content_type);
            }
            state.replied = true;
            return;
        }
        auto headers = head.fields();
        add_headers(headers, result.headers, bounds, false, true);
        if (!no_body)
        {
            state.append_trailers(result.trailers, bounds);
        }
        // add_headers already checked the complete initial section.
        if (state.trailers)
        {
            check_combined_headers(headers, *state.trailers, bounds);
        }
        if (streaming)
        {
            state.count_sent_headers(headers);
        }
        engine.submit(id, headers, !no_body && (streaming || !state.output_body().empty() || state.trailers));
        state.replied = true;
    }

    void respond(wire::stream_id id, stream_state& state, http::response& result, bool streaming = false)
    {
        try
        {
            submit_response(id, state, result, streaming);
            if (dispatch && dispatch->reports)
            {
                if (auto* observation = state.delivery.get())
                {
                    const auto pending = engine.pending_framing(id);
                    observation->head_size = pending - std::min(pending, observation->pending_informational);
                }
            }
        }
        catch (const wire::stream_error& error)
        {
            queue_reset(id, error.code, false);
        }
        catch (const std::logic_error&)
        {
            queue_reset(id, wire::internal_error, false);
        }
    }

    template <class Transport>
    bool receive(Transport& connection)
    {
        // Allow room for incomplete headers and responses awaiting QUIC acknowledgement.
        constexpr std::size_t extra_request_streams = 10;
        datagram_transport = &connection;
        std::vector<std::vector<std::byte>> deferred;
        const bool had_datagrams = receive_datagrams(&deferred);
        bool progress = had_datagrams;
        while (auto stream = quic::detail::driver::try_accept_stream(connection))
        {
            progress = true;
            const auto id = static_cast<wire::stream_id>(stream->id());
            if (stream->is_unidirectional())
            {
                // QUIC independently limits peer unidirectional streams, including control and QPACK.
                transports.try_emplace(id, std::move(*stream));
                continue;
            }
            if (!server)
            {
                // A WebTransport server opens bidirectional streams; the engine checks their signal value.
                if (!engine.webtransport())
                {
                    throw wire::connection_error(
                        wire::stream_creation_error,
                        "HTTP/3 server opened a bidirectional stream"
                    );
                }
                transports.try_emplace(id, std::move(*stream));
                continue;
            }
            peer_bidi_end = std::max(peer_bidi_end, static_cast<std::uint64_t>(id) + 4);
            engine.open_request(id);
            // While WebTransport sessions run, their streams keep arriving after GOAWAY (draft 17 section 4.7): take
            // the stream, and let its WT_STREAM signal or on_request decide. Past the request limit, while
            // serve_until_handoff has not yet decided whether to drain, a new request is refused the same way.
            const bool refuse = (draining || limit_reached) && webtransport_sessions.empty();
            if (refuse || peer_request_transports >= bounds.max_concurrent_streams + extra_request_streams)
            {
                if (!refuse)
                {
                    charge_reset();
                }
                stream->reset(wire::request_rejected);
                engine.close(id, wire::request_rejected);
            }
            else
            {
                transports.try_emplace(id, std::move(*stream));
                ++peer_request_transports;
            }
        }
        if (server)
        {
            peer_bidi_limit = quic::detail::driver::peer_bidi_limit(connection);
            engine.peer_bidi_limit(peer_bidi_limit);
        }
        // A partial QUIC read initializes the scratch prefix before the frame decoder uses it.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
        std::array<char, 16384> bytes;
        std::size_t offset = 0;
        for (auto it = transports.begin(); it != transports.end(); ++offset)
        {
            // A completed input can only have peer end signals or a FIN ACK.
            // During drain even a silent stream may need to be rejected.
            if (it->second.read_fin && !draining && !limit_reached)
            {
                it = transports.skip_while(
                    it,
                    offset,
                    [this](auto row, const auto& watch)
                    {
                        // Watch only a completed input. A reset or stop still needs
                        // the exact peer code. A FIN ACK alone just queues a check
                        // of the contiguous ACK prefix in retire_streams().
                        if (!watch.data || watch.data->send_reset || watch.data->receive_reset)
                        {
                            return false;
                        }
                        if (watch.data->fin_acked)
                        {
                            consider_retirement(row);
                        }
                        return true;
                    },
                    static_cast<wire::stream_id>(quic::detail::driver::signal_limit(connection))
                );
                if (it == transports.end())
                {
                    break;
                }
            }
            const auto current = it++;
            auto& [id, transport] = *current;
            const auto input_state = inspect_transport(current, transport.readable && !transport.read_fin);
            if (input_state.reset_or_stop)
            {
                auto reset_code = quic::detail::driver::peer_reset(transport.stream);
                if (transport.stopped_input && reset_code == wire::no_error)
                {
                    reset_code.reset();
                }
                const auto stop_code = quic::detail::driver::peer_stop(transport.stream);
                // A peer stream that may still turn out to be a WebTransport stream is read before a STOP_SENDING on it
                // is acted upon: the WebTransport peer that stops it no longer wants this side's data, but its header
                // and data still name a session.
                const bool unidentified = input_state.readable && engine.webtransport()
                                          && !transport.stream.is_unidirectional() && !transport.stream.is_local()
                                          && !streams.contains(id);
                if (stop_code && !reset_code && !transport.stopped
                    && webtransport_sessions.contains(static_cast<std::uint64_t>(id)))
                {
                    // On a WebTransport CONNECT stream STOP_SENDING only ends this side's output (draft 17 section 6):
                    // the capsules and FIN the peer still sends close the session in order.
                    transport.stopped = true;
                    consider_retirement(current);
                    engine.stop_output(id);
                    webtransport_sessions.at(static_cast<std::uint64_t>(id))->stop_output();
                    if (auto found = streams.find(id); found != streams.end() && found->second.flow)
                    {
                        found->second.flow->release_output();
                    }
                    progress = true;
                }
                else if (reset_code || (stop_code && !transport.stopped && !unidentified))
                {
                    engine.peer_reset(id);
                    const auto code = reset_code.value_or(stop_code.value_or(wire::request_cancelled));
                    if (!server && !reset_code && code == wire::no_error && !transport.stream.is_unidirectional())
                    {
                        charge_reset();
                        transport.stopped = true;
                        consider_retirement(current);
                        engine.stop_output(id);
                        if (auto found = streams.find(id);
                            found != streams.end() && found->second.job() && found->second.job()->upload)
                        {
                            found->second.job()->upload_stopped = true;
                            found->second.job()->upload->request_cancellation();
                        }
                    }
                    else
                    {
                        reset(
                            id,
                            wire::request_cancelled,
                            code == wire::request_rejected ? "HTTP/3 peer refused the request"
                                                           : "HTTP/3 peer reset the stream",
                            true,
                            code == wire::request_rejected
                        );
                        progress = true;
                        continue;
                    }
                    progress = true;
                }
            }
            // The response is queued. Only the end signals and FIN ACK above still apply, even during drain.
            if (transport.request == request_phase::transport_only)
            {
                continue;
            }
            // While WebTransport sessions run, their peers may still open streams for them (section 4.7).
            if ((draining || limit_reached) && !transport.stream.is_unidirectional() && !streams.contains(id)
                && webtransport_sessions.empty())
            {
                reset(id, wire::request_rejected, "HTTP/3 connection draining");
                progress = true;
                continue;
            }
            if (!input_state.readable || engine.blocked_input(id))
            {
                continue;
            }
            // A busy stream must not starve control/QPACK or other requests.
            for (unsigned batch = 0; batch < 16; ++batch)
            {
                std::span<char> input(bytes);
                // A peer request has no flow before on_request admits it. Check
                // again after each engine read: HEADERS may start a streaming body.
                const auto found =
                    server && transport.request == request_phase::none ? streams.end() : streams.find(id);
                if (found != streams.end() && found->second.flow)
                {
                    input = input.first(input.size() - std::min(input.size(), found->second.flow->input.size()));
                    if (input.empty())
                    {
                        break;
                    }
                }
                quic::detail::driver::stream_input chunk;
                if (!quic::detail::driver::try_read_chunk(transport.stream, pace::as_writable_bytes(input), chunk))
                {
                    break;
                }
                if (!chunk.bytes.empty() && found != streams.end() && found->second.job())
                {
                    found->second.job()->response_started = true;
                }
                const auto consumed = engine.read(id, pace::as_string_view(chunk.bytes), chunk.fin);
                if (!resets.contains(id) && consumed)
                {
                    quic::detail::driver::credit(transport.stream, consumed);
                }
                progress = true;
                if (!webtransport_arrivals.empty())
                {
                    // The stream belongs to a WebTransport session now: it leaves this connection's streams.
                    for (auto& arrival : std::exchange(webtransport_arrivals, {}))
                    {
                        route_webtransport(std::move(arrival));
                    }
                    break;
                }
                if (chunk.fin)
                {
                    transport.read_fin = true;
                    if (const auto watch = quic::detail::driver::watch_signals(transport.stream); watch.data)
                    {
                        transports.set_hint(current, offset, watch);
                    }
                    consider_retirement(current);
                }
                // A RESET_STREAM_AT reaches the stream once its Reliable Size has been read: the next pass handles the
                // reset, which further reads would throw.
                if (transport.read_fin || engine.blocked_input(id) || resets.contains(id)
                    || quic::detail::driver::peer_reset(transport.stream))
                {
                    break;
                }
            }
        }
        if (peer_goaway)
        {
            stop_datagram_tunnels();
        }
        if (!awaiting_settings.empty() && engine.settings_received())
        {
            ready.insert(ready.end(), awaiting_settings.begin(), awaiting_settings.end());
            awaiting_settings.clear();
        }
        if (!early_streams.empty())
        {
            expire_early_streams();
        }
        for (const auto& bytes : deferred)
        {
            deliver_datagram(bytes);
        }
        if (had_datagrams)
        {
            receive_datagrams();
        }
        return process_resets() || progress;
    }

    void block_output(transport_map::iterator it)
    {
        engine.block(it->first, true);
        if (!it->second.blocked())
        {
            blocked_outputs.push_back(it);
            it->second.blocked_slot = blocked_outputs.size() - 1;
        }
    }

    void resume_outputs()
    {
        // Only revisit streams that failed a write. Restore all eligible streams
        // before selecting output so the existing priority and fairness rules apply.
        std::size_t waiting = 0;
        for (const auto& it : blocked_outputs)
        {
            if (it == transports.end())
            {
                continue;
            }
            auto& [id, transport] = *it;
            if (transport.write_fin || transport.stopped)
            {
                transport.blocked_slot = transport_state::no_slot;
                continue;
            }
            using driver = quic::detail::driver;
            if (transport.waiting_for_queue ? driver::defer_bulk_write(transport.stream)
                                            : driver::retry_status(transport.stream) != driver::write_retry::ready)
            {
                if (transport.blocked_slot != waiting)
                {
                    blocked_outputs[waiting] = it;
                    transport.blocked_slot = waiting;
                }
                ++waiting;
                continue;
            }
            transport.waiting_for_queue = false;
            engine.block(id, false);
            transport.blocked_slot = transport_state::no_slot;
        }
        blocked_outputs.resize(waiting);
    }

    void finish_output(transport_map::iterator it, std::size_t written, std::size_t body)
    {
        auto& [id, transport] = *it;
        transport.write_fin = true;
        if (!transport.read_fin || !transport.writable || transport.stopped || engine.blocked_input(id))
        {
            consider_retirement(it);
        }
        // Return admission capacity now. The transport and its signal watch stay until
        // a reset or a contiguous ACK through FIN, retaining the peer's stream limit.
        else if (
            release_request_slot(transport) && !transport.stopped_input && !handoff && !until_handoff
            && !engine.webtransport()
        )
        {
            if (const auto owner = streams.find(id); owner != streams.end() && owner->second.can_release_response())
            {
                // QUIC copied or pinned the body. Drop the wire views before their backing storage.
                engine.close_buffered(id, body);
                if (dispatch)
                {
                    auto& request = owner->second.server().request;
                    const auto profile = dispatch->io.profile();
                    http::detail::idle_targets::release(request.target, profile);
                    if (request.headers.size() > 1)
                    {
                        http::detail::idle_headers::local().put(request.headers, profile);
                    }
                }
                streams.erase(owner);
                transport.request = request_phase::transport_only;
                ++transport_only_requests;
                return;
            }
        }
        engine.advance(id, written);
        engine.block(id, true);
    }

    bool flush()
    {
        // Idle expiry and a listener drain can both start after receive(). Queue
        // GOAWAY before drained() can decide that an empty connection is done.
        if (draining && !goaway_queued)
        {
            engine.submit_goaway(highest_accepted + 4);
            goaway_queued = true;
            drain_webtransport();
        }
        bool progress = false;
        if (!blocked_outputs.empty())
        {
            resume_outputs();
        }
        using driver = quic::detail::driver;
        constexpr std::size_t max_batch = 256;
        for (std::size_t batch = 0; batch < max_batch; ++batch)
        {
            auto output = engine.write();
            if (output.id < 0)
            {
                break;
            }
            const auto it = transport_at(output.id);
            auto& transport = it->second;
            const auto& [framing, body] = output.chunks;
            if (!output.fin && body.size() >= wire::detail::data_chunk_size / 2
                && driver::defer_bulk_write(transport.stream))
            {
                // Leave the application buffer in place. This is local queue
                // pressure, so it must not start a peer flow-control timeout.
                block_output(it);
                transport.stalled = {};
                transport.waiting_for_queue = true;
                continue;
            }
            bool at_limit = false;
            if (output.backing && !output.fin && body.size() <= wire::detail::data_chunk_size)
            {
                const auto [room, limited] = driver::bulk_write_capacity(transport.stream);
                batch += engine.extend_body(output, room, max_batch - batch, limited);
                at_limit = limited && framing.size() + body.size() == room;
            }
            const auto written = driver::try_write(
                transport.stream,
                pace::as_bytes(framing),
                pace::as_bytes(body),
                output.fin,
                output.backing
            );
            const bool all = written == framing.size() + body.size();
            const bool partial_body = (!all || at_limit) && output.backing;
            if (output.id == control_id && written)
            {
                note_settings_output(framing.substr(0, written), transport.written);
            }
            transport.written += written;
            written_total += written;
            if (dispatch && dispatch->reports)
            {
                // Only request streams contribute. QPACK control streams and 1xx prefixes are excluded.
                auto owner = streams.find(output.id);
                if (owner != streams.end() && owner->second.replied)
                {
                    auto& delivery = owner->second.delivery;
                    if (auto* observation = delivery.get())
                    {
                        const auto skip = std::min(observation->pending_informational, written);
                        observation->pending_informational -= skip;
                        observation->bytes += written - skip;
                        if (observation->head_size && observation->bytes >= observation->head_size)
                        {
                            observation->sent_head();
                            observation->head_size = 0;
                        }
                        if (written > framing.size())
                        {
                            observation->payload += written - framing.size();
                        }
                        if (all && output.fin)
                        {
                            delivery.finish(false);
                        }
                    }
                }
            }
            if (all && output.fin)
            {
                finish_output(it, written, body.size());
                progress = true;
                continue;
            }
            engine.advance(output.id, written);
            progress = progress || written != 0;
            if (!written
                || (partial_body && driver::retry_status(transport.stream) == driver::write_retry::queue_limited))
            {
                // A short immutable write can fill the local send buffer.
                // Skip the empty retry, but let QUIC report a new peer limit.
                block_output(it);
            }
        }
        // A whole turn can be spent on refused writes. Yield to the worker
        // and visit the remaining streams even if no bytes were accepted.
        // Once all streams are blocked, wait for a transport event as usual.
        return process_resets() || progress || engine.has_scheduled_output();
    }

    // Inspect credit at expiry. A flow-control update can arrive with the timer, before flush retries the write.
    // A stream waiting for shared credit expires only when the whole connection has stopped making progress.
    bool reset_stalled(std::chrono::steady_clock::time_point now, std::chrono::milliseconds limit)
    {
        if (blocked_outputs.empty())
        {
            connection_stalled = {};
        }
        else if (connection_stalled == std::chrono::steady_clock::time_point{} || written_total != stalled_total)
        {
            connection_stalled = now;
            stalled_total = written_total;
        }
        const bool connection_expired =
            connection_stalled != std::chrono::steady_clock::time_point{} && now - connection_stalled >= limit;
        std::vector<wire::stream_id> expired;
        for (auto& [id, transport] : transports)
        {
            if (transport.stream.is_unidirectional() || !transport.blocked() || transport.stopped
                || transport.waiting_for_queue)
            {
                transport.stalled = {};
                continue;
            }
            using driver = quic::detail::driver;
            const auto retry = driver::retry_status(transport.stream);
            if (retry == driver::write_retry::ready || retry == driver::write_retry::queue_limited)
            {
                // Pending acknowledgements can fill the local send buffer even
                // when the peer has granted ample flow-control credit.
                transport.stalled = {};
                continue;
            }
            if (transport.stalled == std::chrono::steady_clock::time_point{}
                || transport.written != transport.stalled_sent)
            {
                transport.stalled = now;
                transport.stalled_sent = transport.written;
            }
            else if (
                now - transport.stalled >= limit && (retry == driver::write_retry::stream_limited || connection_expired)
            )
            {
                expired.push_back(id);
            }
        }
        for (const auto id : expired)
        {
            reset(id, wire::request_cancelled, "HTTP/3 send timeout");
        }
        return !expired.empty();
    }

    // serve_until_handoff: whether a buffered request may still get a response that switches.
    [[nodiscard]] bool switch_possible() const
    {
        return std::ranges::any_of(
            streams,
            [this](const auto& entry)
            {
                const auto& [id, stream] = entry;
                return !stream.flow && !stream.replied && !stream.connect_request && !resets.contains(id);
            }
        );
    }

    bool requests_empty() const
    {
        return streams.empty() && !transport_only_requests;
    }

    bool drained() const
    {
        return requests_empty() && !engine.control_pending()
               && std::ranges::all_of(
                   transports,
                   [](const auto& entry)
                   {
                       const auto& value = entry.second;
                       return value.stream.is_unidirectional()
                              && (!value.stream.is_local()
                                  || (!value.blocked()
                                      && quic::detail::driver::pending_write_bytes(value.stream) == 0));
                   }
               );
    }

    // While a handoff waits for the acknowledgement of its response, without reading: the peer's RESET_STREAM and
    // STOP_SENDING on the request streams that remain end them, as receive() would, so that their output stops.
    bool inspect_peer_ends()
    {
        std::vector<wire::stream_id> ended;
        for (auto it = transports.begin(); it != transports.end(); ++it)
        {
            const auto& [id, transport] = *it;
            if (transport.stream.is_unidirectional())
            {
                continue;
            }
            if (!inspect_transport(it, false).reset_or_stop)
            {
                continue;
            }
            auto reset_code = quic::detail::driver::peer_reset(transport.stream);
            if (transport.stopped_input && reset_code == wire::no_error)
            {
                reset_code.reset();
            }
            if (reset_code || (!transport.stopped && quic::detail::driver::peer_stop(transport.stream)))
            {
                ended.push_back(id);
            }
        }
        for (const auto id : ended)
        {
            engine.peer_reset(id);
            reset(id, wire::request_cancelled, "HTTP/3 peer reset the stream", true);
        }
        return !ended.empty();
    }

    std::vector<quic::stream> take_streams()
    {
        std::vector<quic::stream> retained;
        retained.reserve(transports.size());
        for (auto& [id, wire] : transports)
        {
            retained.push_back(std::move(wire.stream));
        }
        return retained;
    }

    bool retire_streams()
    {
        // Buffered replies have already released their request and engine
        // rows. Keep a batch of complete acknowledgements in receive order:
        // QUIC can extend its closed range instead of rebuilding it in reverse.
        const auto settled = [](transport_map::iterator it)
        {
            const auto& transport = it->second;
            return transport.request == request_phase::transport_only && !transport.blocked()
                   && quic::detail::driver::send_complete(transport.stream)
                   && !quic::detail::driver::pending_write_bytes(transport.stream);
        };
        if (retiring.size() > 1 && transport_only_requests >= retiring.size() && std::ranges::all_of(retiring, settled))
        {
            transport_only_requests -= retiring.size();
            peer_request_transports -= retiring.size();
            transports.erase_batch(retiring);
            retiring.clear();
            return true;
        }
        bool retired = false;
        for (std::size_t slot = 0; slot < retiring.size();)
        {
            const auto it = retiring[slot];
            auto& [id, transport] = *it;
            if (engine.blocked_input(id))
            {
                ++slot;
                continue;
            }
            release_request_slot(transport);
            if (transport.writable && !transport.stopped
                && (!quic::detail::driver::send_complete(transport.stream)
                    || quic::detail::driver::pending_write_bytes(transport.stream)))
            {
                ++slot;
                continue;
            }
            if (transport.request != request_phase::transport_only)
            {
                if (const auto found = streams.find(id); found != streams.end())
                {
                    buffered -= found->second.buffered;
                    if (found->second.flow)
                    {
                        auto& flow = *found->second.flow;
                        credit(id, std::exchange(flow.credit, 0) + flow.input.size());
                    }
                    if (auto* job = found->second.job(); job && !job->done)
                    {
                        job->complete(std::move(found->second.response()));
                    }
                    switch_delivered = switch_delivered || switch_stream == id;
                    streams.erase(found);
                    close_webtransport(id);
                }
                engine.close(id, wire::no_error);
            }
            erase_transport(it);
            retired = true;
        }
        return retired;
    }
};

void require_h3(const transport_connection& transport)
{
    if (transport.selected_protocol() != "h3")
    {
        throw std::invalid_argument("HTTP/3 requires negotiated ALPN h3");
    }
}

void validate_server_options(const server_options& options)
{
    for (const auto& timeout : {options.idle_timeout, options.request_timeout, options.send_timeout})
    {
        if (timeout && timeout->count() <= 0)
        {
            throw std::invalid_argument("HTTP/3 server timeouts must be positive");
        }
    }
}

task<void> isolated(
    transport_connection connection,
    http::handler handle,
    server_options options,
    http::drain_signal* drain = nullptr
)
{
    try
    {
        co_await serve_drainable_connection(std::move(connection), std::move(handle), options, drain);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed peer only ends its connection
    {
        // A malformed peer does not stop the listener.
    }
}

// A one-shot call owns its connection, and its context may stop as soon as it completes: send the CONNECTION_CLOSE
// before the call's failure propagates. Only a stopping context ends that wait early, and it does not replace the
// failure.
task<void> close_after_failure(transport_connection& transport, std::uint64_t code)
{
    try
    {
        co_await pace::quic::detail::driver::close_flushed(transport, code);
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the call's own failure propagates instead
    {
    }
}

task<std::vector<http::response>> run_client(
    session& state,
    transport_connection& transport,
    std::string authority,
    std::vector<http::request> requests,
    bool handoff
)
{
    state.validate_batch(authority, requests);
    require_h3(transport);
    // A handoff waits for its request stream to settle so the connection can be reused. After a
    // rejection the server closes the connection, possibly before acknowledging the request.
    const auto rejected = [&]
    {
        if (!handoff || state.responses.empty() || state.completed != state.responses.size())
        {
            return false;
        }
        const auto status = state.responses.front().status;
        return status < 200 || status >= 300;
    };
    std::exception_ptr failure;
    std::uint64_t code = wire::internal_error;
    try
    {
        co_await state.initialize(transport);
        state.responses.resize(requests.size());
        std::size_t next = 0;
        for (;;)
        {
            bool progress = state.receive(transport);
            if (const auto limit = state.goaway)
            {
                state.refuse_after_goaway(*limit);
                if (next < requests.size())
                {
                    state.refused = std::make_exception_ptr(http::request_refused("HTTP/3 peer ended session"));
                    state.completed += requests.size() - next;
                    next = requests.size();
                }
            }
            else
            {
                progress = state.submit(transport, authority, requests, next) || progress;
            }
            progress = state.flush() || progress;
            progress = state.retire_streams() || progress;
            if (state.completed == state.responses.size() && (state.streams.empty() || rejected()))
            {
                if (state.refused)
                {
                    std::rethrow_exception(state.refused);
                }
                if (!handoff)
                {
                    co_await pace::quic::detail::driver::close_flushed(transport, wire::no_error);
                }
                break;
            }
            if (progress)
            {
                co_await transport.context().yield();
            }
            else
            {
                co_await pace::quic::detail::driver::wait_events(transport);
            }
        }
        co_return std::move(state.responses);
    }
    catch (const wire::connection_error& error)
    {
        failure = std::current_exception();
        code = error.code;
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::connection_aborted || !rejected())
        {
            failure = std::current_exception();
        }
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure)
    {
        co_await close_after_failure(transport, code);
        std::rethrow_exception(failure);
    }
    co_return std::move(state.responses);
}

// A plain function keeps the callback temporary out of the coroutine frame that may later
// throw (MSVC x86 can destroy such a temporary again while unwinding).
io_context::timer_handle wake_at(transport_connection& transport, std::chrono::steady_clock::time_point deadline)
{
    return transport.context().call_at(deadline, [&transport] { pace::quic::detail::driver::wake(transport); });
}

// Sets `due` and wakes the connection at `deadline`.
io_context::timer_handle flag_at(
    transport_connection& transport,
    std::chrono::steady_clock::time_point deadline,
    bool& due
)
{
    return transport.context().call_at(
        deadline,
        [&transport, &due]
        {
            due = true;
            pace::quic::detail::driver::wake(transport);
        }
    );
}

// Keep handler argument temporaries out of the server coroutine's exception frame on MSVC x86.
bool start_ready_handlers(session& state, http::http_dispatch& dispatch, bool allow_inline_reply)
{
    if (state.ready.empty())
    {
        return false;
    }
    // Keep a hint for this ready batch only. The static router validates
    // the current method and path before selecting a synchronous callback.
    http::detail::handler_base::route_key key;
    http::detail::handler_base::route_hint hint{.exact = &key};
    const auto* root = http::detail::handler_access::get(dispatch.handle);
    const auto* origin = allow_inline_reply && root ? root->origin_site() : nullptr;
    bool dispatched = false;
    // Count slots once so immediately completed handlers cannot monopolize the reactor.
    const auto slots =
        std::min(state.bounds.max_concurrent_handlers, state.bounds.max_concurrent_streams) - dispatch.active;
    for (std::size_t i = 0; i < slots && !state.ready.empty() && !dispatch.failure; ++i)
    {
        const auto id = state.ready.front();
        state.ready.pop_front();
        auto found = state.streams.find(id);
        if (found == state.streams.end())
        {
            continue;
        }
        dispatched = true;
        auto& request = found->second.server().request;
#ifdef PACE_HAS_TLS
        // RFC 8470: 0-RTT can be replayed, so only safe methods may act on it. Handlers and
        // gateways see early requests through request.early_data, as on HTTP/1.
        if (auto transport = state.transports.find(id); transport != state.transports.end())
        {
            request.early_data = transport->second.stream.received_early_data();
        }
#endif
        const bool safe = request.method == "GET" || request.method == "HEAD" || request.method == "OPTIONS";
        if (!safe && (request.early_data || request.header("Early-Data") == "1"))
        {
            if (found->second.flow)
            {
                found->second.flow->finish();
            }
            request = {};
            http::response rejected{.status = 425, .body = "Too Early\n"};
            state.respond(id, found->second, rejected);
            continue;
        }
        auto& item = found->second;
        const auto* routed = dispatch.reports ? item.delivery.begin(*dispatch.reports, request, item.received)
                             : item.site_host && !item.flow && !request.route_snapshot ? origin
                                                                                       : nullptr;
        dispatch.start(
            id,
            std::move(request),
            found->second.flow,
            std::exchange(found->second.buffered, 0),
            !found->second.flow,
            [&](http::response& reply, std::size_t bytes)
            {
                // A transport handoff is decided across the whole completion batch.
                if (!allow_inline_reply)
                {
                    return false;
                }
                state.buffered -= bytes;
                state.respond(id, found->second, reply);
                return true;
            },
            routed,
            dispatch.reports ? nullptr : &hint
        );
    }
    return dispatched;
}

// How run_server serves a connection: until it ends; for serve_for_handoff, one request whose 2xx response hands
// the connection off; or for serve_until_handoff, until a handler marks a 2xx response as the switch.
enum class server_mode
{
    serve,
    handoff,
    until_handoff
};

// The switch of serve_until_handoff: request streams other than `switched` are reset and their handlers cancelled,
// except those whose complete response only waits for delivery, which needs no further input. Request streams whose
// head has not arrived are reset too, so that only HTTP/3's own streams pass to the application.
void reset_for_switch(session& state, wire::stream_id switched)
{
    std::vector<wire::stream_id> cancelled;
    for (const auto& [id, stream] : state.streams)
    {
        const bool delivering = stream.replied && stream.incoming_complete && !stream.tunnel
                                && (!stream.flow || stream.flow->finished) && !state.resets.contains(id);
        if (id != switched && !delivering)
        {
            cancelled.push_back(id);
        }
    }
    for (const auto& [id, transport] : state.transports)
    {
        // Client-initiated bidirectional streams have the two low bits clear.
        if (id != switched && (id & 3) == 0 && !state.streams.contains(id))
        {
            cancelled.push_back(id);
        }
    }
    for (const auto id : cancelled)
    {
        state.reset(id, wire::request_cancelled, "HTTP/3 connection switched to its application protocol");
    }
}

task<bool> run_server(
    session& state,
    transport_connection& transport,
    http::handler handle,
    server_mode mode,
    http::handler_error_callback on_error,
    http::drain_signal* drain = nullptr
)
{
    require_h3(transport);
    state.parse_errors = drain && drain->counts ? &drain->counts->http3_errors : nullptr;
    const bool handoff = mode == server_mode::handoff;
    const bool until_handoff = mode == server_mode::until_handoff;
    bool dispatched = false;
    bool accepted = false;
    bool lingering = false;
    // serve_until_handoff: a handler marked its response as the switch, and the stream that carries it.
    bool switching = false;
    // The marked response arrived in this batch; the other requests are reset after it.
    bool switch_pending = false;
    // The connection passes to the application: the loop ended at the handoff, not by a failure or its end.
    bool handed_off = false;
    auto dispatch = std::make_shared<pace::http::http_dispatch>(
        transport.context(),
        std::move(handle),
        co_await this_task::cancellation()
    );
    dispatch->on_error = std::move(on_error);
    auto connection_info = std::make_shared<http::connection_info>();
    connection_info->secure = true;
    connection_info->server_name = quic::detail::driver::server_name(transport);
    const auto peer = transport.remote_endpoint();
    connection_info->peer.emplace(peer.address, peer.port, peer.family, peer.scope_id);
    state.connection_info = std::move(connection_info);
    state.handoff = handoff;
    state.until_handoff = until_handoff;
    state.dispatch = handoff ? nullptr : dispatch.get();
    dispatch->connect_tunnels = !handoff;
    dispatch->unsupported_extended_connect = 501;
    std::exception_ptr failure;
    bool waiting_for_transport = false;
    dispatch->wake = [&]
    {
        if (waiting_for_transport)
        {
            pace::quic::detail::driver::wake(transport);
        }
    };
    pace::http::close_http_dispatch close{*dispatch};
    // One timer, armed for the earliest request or idle deadline, wakes the loop to enforce them.
    std::optional<std::chrono::steady_clock::time_point> idle_since;
    auto armed = std::chrono::steady_clock::time_point::max();
    io_context::timer_handle timeout_timer;
    bool timeouts_due = true;
    bool was_idle = false;
    // The send timeout: a timer ticking a quarter of it apart compares what was written. It is armed only while
    // a stream waits for flow-control credit, so neither a response that leaves at once nor an idle open stream
    // arms it.
    io_context::timer_handle send_timer;
    bool send_armed = false;
    bool send_due = false;
    // A graceful stop drains like an idle timeout: GOAWAY, then close once the open streams finish.
    bool drain_due = drain && drain->requested();
    bool retire_due = false;
    std::optional<io_context::timer_handle> retire_timer;
    http::drain_signal::subscription drain_subscription{
        drain,
        [&]
        {
            drain_due = true;
            pace::quic::detail::driver::wake(transport);
        }
    };
    try
    {
        co_await state.initialize(transport);
        for (;;)
        {
            // Once the handoff request is dispatched, or a handler has marked the switch, leave subsequent incoming
            // streams and datagrams in QUIC's queues, even while the response is awaiting ACK. Only the peer's
            // resets and STOP_SENDINGs of the streams that remain are still observed.
            const bool quiet = (handoff && dispatched) || switching;
            bool progress = !quiet && state.receive(transport);
            if (quiet)
            {
                progress = state.inspect_peer_ends() || progress;
                progress = state.process_resets() || progress;
            }
            if (start_ready_handlers(state, *dispatch, mode == server_mode::serve))
            {
                dispatched = true;
                progress = true;
            }
            if (dispatch->failure)
            {
                std::rethrow_exception(dispatch->failure);
            }
            for (auto& result : dispatch->completed)
            {
                state.buffered -= result.buffered_body;
                auto found = state.streams.find(result.id);
                if (found == state.streams.end())
                {
                    continue;
                }
                auto& stream = found->second;
                if (result.malformed_capsule)
                {
                    state.reset(result.id, wire::message_error, "HTTP/3 malformed capsule", true);
                    progress = true;
                    continue;
                }
                if (result.cancelled)
                {
                    state.reset(result.id, wire::request_cancelled, "HTTP/3 handler cancelled");
                    progress = true;
                    continue;
                }
                if (result.error && stream.replied)
                {
                    state.reset(result.id, wire::internal_error, "HTTP/3 streamed response interrupted");
                    progress = true;
                    continue;
                }
                if (!result.error && stream.flow && stream.flow->datagram_protocol && !stream.incoming_complete)
                {
                    state.reset(result.id, wire::request_cancelled, "HTTP/3 datagram tunnel ended");
                    progress = true;
                    continue;
                }
                if (!stream.flow || result.error)
                {
                    if (stream.flow)
                    {
                        stream.flow->discard_response();
                    }
                    accepted = result.response.status >= 200 && result.response.status < 300;
                    const bool marked = until_handoff && !switching && accepted && result.response.handoff
                                        && !stream.flow && !result.error && !stream.connect_request;
                    state.respond(result.id, stream, result.response);
                    if ((handoff || marked) && state.streams.contains(result.id) && !state.resets.contains(result.id))
                    {
                        state.switch_stream = result.id;
                        // The rest of this batch completes first: a response finished with the marked one is
                        // delivered, not reset.
                        switching = marked;
                        switch_pending = marked;
                    }
                }
                if (stream.flow && stream.flow->finished && !stream.tunnel && !stream.incoming_complete
                    && !state.resets.contains(result.id))
                {
                    const auto status = stream.flow->head ? stream.flow->head->status : stream.server().status;
                    if (status >= 400)
                    {
                        state.stop_upload(result.id);
                    }
                }
                progress = true;
            }
            dispatch->completed.clear();
            if (std::exchange(dispatch->stream_activity, false))
            {
                for (auto& [id, stream] : state.streams)
                {
                    if (!stream.flow)
                    {
                        continue;
                    }
                    auto& flow = *stream.flow;
                    state.credit(id, std::exchange(flow.credit, 0));
                    for (const auto& interim : flow.informational)
                    {
                        state.inform(id, interim);
                    }
                    flow.informational.clear();
                    if (flow.head && (!flow.suppress || flow.finished))
                    {
                        state.respond(id, stream, *flow.head, true);
                        flow.head.reset();
                    }
                    if (std::exchange(flow.resume, false) && std::exchange(flow.deferred, false))
                    {
                        state.engine.resume(id);
                    }
                }
                progress = true;
            }
            if (std::exchange(switch_pending, false))
            {
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access): set with switch_pending
                reset_for_switch(state, *state.switch_stream);
                progress = true;
            }
            const bool idle = state.idle_timeout && !state.draining && state.requests_empty() && !dispatch->active;
            // A later request deadline cannot precede an armed one.
            // Finished headers alone need no new timeout scan.
            const bool opened = std::exchange(state.request_timer_pending, false);
            if ((state.request_timeout || state.idle_timeout)
                && (std::exchange(timeouts_due, false) || idle != was_idle
                    || (opened && armed == std::chrono::steady_clock::time_point::max())))
            {
                was_idle = idle;
                const auto now = std::chrono::steady_clock::now();
                auto next = std::chrono::steady_clock::time_point::max();
                if (state.request_timeout)
                {
                    std::vector<wire::stream_id> expired;
                    for (const auto& [id, stream] : state.streams)
                    {
                        // A CONNECT is complete with its head, unless it still waits for the client's SETTINGS.
                        if (stream.incoming_complete || state.resets.contains(id)
                            || (stream.connect_request
                                && std::ranges::find(state.awaiting_settings, id) == state.awaiting_settings.end()))
                        {
                            continue;
                        }
                        const auto due = stream.opened + *state.request_timeout;
                        if (due <= now)
                        {
                            expired.push_back(id);
                        }
                        else
                        {
                            next = std::min(next, due);
                        }
                    }
                    for (const auto id : expired)
                    {
                        state.reset(id, wire::request_cancelled, "HTTP/3 request timeout");
                        progress = true;
                    }
                }
                if (idle)
                {
                    idle_since = idle_since.value_or(now);
                    const auto due = *idle_since + *state.idle_timeout;
                    if (due <= now)
                    {
                        // Idle past the limit: GOAWAY, then close once drained.
                        state.draining = true;
                        progress = true;
                    }
                    else
                    {
                        next = std::min(next, due);
                    }
                }
                else
                {
                    idle_since.reset();
                }
                if (next != armed)
                {
                    timeout_timer.cancel();
                    armed = next;
                    if (next != std::chrono::steady_clock::time_point::max())
                    {
                        timeout_timer = flag_at(transport, next, timeouts_due);
                    }
                }
            }
            if (std::exchange(send_due, false) && state.send_timeout)
            {
                send_armed = false;
                progress = state.reset_stalled(std::chrono::steady_clock::now(), *state.send_timeout) || progress;
            }
            if (drain_due && !state.draining && !handoff)
            {
                state.draining = true;
                progress = true;
            }
            if (state.limit_reached && !switching && !state.draining && !state.switch_possible())
            {
                // The last permitted request, and those before it, did not switch: drain as serve_connection does.
                state.draining = true;
                progress = true;
            }
            progress = state.flush() || progress;
            progress = state.retire_streams() || progress;
            if (switching && !state.switch_delivered && !state.streams.contains(state.switch_stream.value_or(-1)))
            {
                // The peer reset or stopped the marked response's stream, or the send timeout did: no switch.
                break;
            }
            if (switching && state.streams.empty())
            {
                // The marked response and those still delivered at the switch have been acknowledged.
                handed_off = true;
                break;
            }
            if (state.draining && (retire_timer || state.drained()))
            {
                if (drain_due || state.peer_goaway || state.accepted < state.bounds.max_requests_per_connection
                    || retire_due)
                {
                    transport.close(wire::no_error);
                    break;
                }
                if (!retire_timer)
                {
                    // The transport can ACK the last response before the peer's
                    // pool has acted on GOAWAY. Keep rejecting raced requests for
                    // one bounded RTT instead of racing them with CONNECTION_CLOSE.
                    // New arrivals never extend the window. Shutdown bypasses it.
                    using namespace std::chrono;
                    const auto grace = std::clamp<microseconds>(transport.statistics().smoothed_rtt, 5ms, 25ms);
                    retire_timer.emplace(flag_at(transport, steady_clock::now() + grace, retire_due));
                }
            }
            if (handoff && dispatched && state.streams.empty())
            {
                // Only an acknowledged response switches; a reset stream does not.
                handed_off = accepted && state.switch_delivered;
                if (!accepted)
                {
                    // The response is queued, but its FIN may still need a retransmission that
                    // closing now would cancel. Wait for the client to close, for a short while.
                    lingering = true;
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                    auto timer = wake_at(transport, deadline);
                    while (std::chrono::steady_clock::now() < deadline)
                    {
                        co_await pace::quic::detail::driver::wait_events(transport);
                    }
                }
                break;
            }
            // An active sibling can keep the connection busy for the entire
            // timeout. Check stalled streams even on turns that made progress.
            if (state.send_timeout && !send_armed && !state.blocked_outputs.empty())
            {
                send_armed = true;
                send_timer = flag_at(
                    transport,
                    std::chrono::steady_clock::now() + std::max(*state.send_timeout / 4, std::chrono::milliseconds(1)),
                    send_due
                );
            }
            if (progress)
            {
                co_await transport.context().yield();
            }
            else
            {
                waiting_for_transport = true;
                co_await pace::quic::detail::driver::wait_events(transport);
                waiting_for_transport = false;
            }
        }
    }
    catch (const wire::connection_error& error)
    {
        if (state.parse_errors && error.code != wire::internal_error && error.code != wire::no_error)
        {
            state.parse_errors->fetch_add(1, std::memory_order_relaxed);
        }
        transport.close(error.code);
        failure = std::current_exception();
    }
    catch (const std::system_error& error)
    {
        transport.close(wire::no_error);
        // A client may close immediately after receiving a rejection, before its
        // final transport ACK arrives. Never publish a successful handoff on EOF.
        const bool rejection_sent =
            handoff && !accepted
            && std::ranges::any_of(
                state.transports,
                [](const auto& entry) { return !entry.second.stream.is_unidirectional() && entry.second.write_fin; }
            );
        if (error.code() != std::errc::connection_aborted || (handoff && !rejection_sent && !lingering))
        {
            failure = std::current_exception();
        }
    }
    catch (...)
    {
        transport.close(wire::internal_error);
        failure = std::current_exception();
    }
    if (!handed_off)
    {
        state.receive_last_datagrams();
    }
    dispatch->close();
    co_await dispatch->drain();
    // The server may also be the last work on its context: let a CONNECTION_CLOSE queued above leave first.
    try
    {
        co_await pace::quic::detail::driver::flush_close(transport);
    }
    catch (const std::system_error&)
    {
        if (!failure)
        {
            failure = std::current_exception();
        }
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    co_return handed_off;
}
} // namespace

template <class Transport>
static task<void> drive_pool_impl(
    http::pool_connection& pool,
    Transport& transport,
    limits bounds,
    control_streams* control = nullptr,
    bool webtransport = false
)
{
    struct close_connection
    {
        Transport& connection;
        std::uint64_t code = wire::no_error;

        explicit close_connection(Transport& transport)
            : connection(transport)
        {
        }

        close_connection(const close_connection&) = delete;
        close_connection& operator=(const close_connection&) = delete;

        ~close_connection()
        {
            connection.close(code);
        }
    } close{transport};

    require_h3(transport);
    session state(transport.context(), false, bounds, datagrams_negotiated(transport), webtransport);
    if (control)
    {
        state.bind_control(*control);
    }
    else
    {
        co_await state.initialize(transport);
    }

    const http::reset_pool_wake reset(pool);

    pool.wake = [&] { pace::quic::detail::driver::wake(transport); };
    bool goaway_sent = false;
    try
    {
        while (!pool.closing)
        {
            pool.refresh();
            if (pool.closing)
            {
                break;
            }
            bool progress = state.receive(transport);
            if (pool.on_settings && state.engine.settings_received())
            {
                auto limit = bounds.max_concurrent_streams;
                const auto available = pace::quic::detail::driver::outgoing_bidi_credit(transport);
                limit = state.streams.size() + static_cast<std::size_t>(std::min<std::uint64_t>(available, limit));
                pool.observe_settings(limit, state.engine.extended_connect());
            }
            if (const auto limit = state.goaway)
            {
                pool.retire();
                state.refuse_after_goaway(*limit);
            }
            for (auto it = state.streams.begin(); it != state.streams.end();)
            {
                const auto& [id, stream] = *it++;
                if (stream.flow)
                {
                    state.credit(id, std::exchange(stream.flow->credit, 0));
                    if (std::exchange(stream.flow->resume, false) && std::exchange(stream.flow->deferred, false))
                    {
                        state.engine.resume(id);
                    }
                }
                if (stream.job()->abandoned && !stream.job()->done)
                {
                    // A tunnel that a malformed capsule failed outside on_data (one the connection held for it, say)
                    // resets its stream as on_data does.
                    if (stream.flow && stream.flow->datagrams && stream.flow->datagrams->failure)
                    {
                        state.reset(id, wire::message_error, "HTTP/3 malformed capsule");
                    }
                    else
                    {
                        state.reset(id, wire::request_cancelled, "HTTP/3 request cancelled");
                    }
                    progress = true;
                }
            }
            for (const auto& job : pool.jobs)
            {
                if (!job->submitted && !job->done && !job->abandoned)
                {
                    if (state.streams.size() >= bounds.max_concurrent_streams)
                    {
                        break;
                    }
                    if (!job->outgoing.connect_protocol.empty())
                    {
                        if (!state.engine.settings_received())
                        {
                            continue;
                        }
                        if (!state.engine.extended_connect())
                        {
                            job->fail(
                                std::make_exception_ptr(
                                    http::protocol_error("HTTP/3 peer did not enable extended CONNECT")
                                )
                            );
                            continue;
                        }
                        // A WebTransport session needs the server's SETTINGS_WT_ENABLED, HTTP Datagrams and the
                        // reset_stream_at transport parameter (draft 17 section 3.1).
                        if (webtransport && webtransport_wire::is_protocol(job->outgoing.connect_protocol)
                            && (!state.engine.webtransport() || !state.engine.datagrams()
                                || !transport.reset_stream_at_supported()))
                        {
                            job->fail(
                                std::make_exception_ptr(http::protocol_error("HTTP/3 peer did not enable WebTransport"))
                            );
                            continue;
                        }
                    }
                    if (!job->submit(
                            [&]
                            {
                                auto headers = state.request_headers(job->authority, job->outgoing, job->flow.get());
                                auto stream = pace::quic::detail::driver::try_open_stream(transport);
                                if (!stream)
                                {
                                    return false;
                                }
                                state.submit_stream(std::move(*stream), std::move(headers), job->outgoing, 0, job);
                                return true;
                            }
                        ))
                    {
                        break;
                    }
                    progress = true;
                }
            }
            if (pool.drain_requested)
            {
                state.stop_datagram_tunnels();
            }
            if (pool.drain_requested && pool.jobs.empty() && !goaway_sent)
            {
                state.engine.submit_goaway(0);
                goaway_sent = true;
            }
            progress = state.flush() || progress;
            // Retiring a stream can free a slot for a queued request without more QUIC events.
            progress = state.retire_streams() || progress;
            if (goaway_sent && state.drained())
            {
                // close_gracefully() completes when the CONNECTION_CLOSE has left.
                co_await pace::quic::detail::driver::close_flushed(transport, wire::no_error);
                break;
            }
            pool.refresh();
            if (pool.closing)
            {
                break;
            }
            if (progress)
            {
                co_await pool.io.yield();
            }
            else
            {
                co_await pace::quic::detail::driver::wait_events(transport);
            }
        }
        if (pool.closing && pool.drain_requested)
        {
            // close_gracefully() stopped waiting for the drain and closes at once: it still completes only when the
            // CONNECTION_CLOSE has left.
            co_await pace::quic::detail::driver::close_flushed(transport, wire::no_error);
        }
    }
    catch (const wire::connection_error& error)
    {
        close.code = error.code;
        throw;
    }
}

task<ready_transport> open_control_streams(transport_connection transport, deadline expires)
{
    try
    {
        require_h3(transport);
        auto streams = co_await with_deadline(expires, session::open_streams(transport));
        co_return ready_transport{std::move(transport), std::move(streams)};
    }
    catch (...)
    {
        transport.close(wire::no_error);
        throw;
    }
}

task<void> drive_pool(http::pool_connection& pool, ready_transport transport, limits bounds)
{
    co_await drive_pool_impl(pool, transport.connection, bounds, &transport.control);
}

task<void> drive_pool(http::pool_connection& pool, transport_connection transport, limits bounds)
{
    co_await drive_pool_impl(pool, transport, bounds);
}

struct connection::impl : http::pool_connection
{
    std::string authority;
    channel<bool> finished;
    channel<bool> settings;
    std::exception_ptr failure;

    impl(io_context& context, std::string name, limits bounds, bool enable_webtransport = false)
        : http::pool_connection(context)
        , authority(std::move(name))
        , finished(context, 1)
        , settings(context, 1)
        , body_limit(bounds.max_streamed_body_bytes)
        , webtransport(enable_webtransport)
    {
        capacity = bounds.max_concurrent_streams;
        request_limit = bounds.max_requests_per_connection;
        on_settings = [this] { settings.close(); };
    }

    static std::shared_ptr<impl> start(
        transport_connection transport,
        std::string authority,
        limits bounds,
        bool webtransport = false
    )
    {
        require_h3(transport);
        if (!validation::valid_authority(authority))
        {
            throw std::invalid_argument("HTTP/3 requires an authority");
        }
        auto& io = transport.context();
        auto state = std::make_shared<impl>(io, std::move(authority), validate_limits(bounds), webtransport);
        io.spawn(run(state, std::move(transport), bounds));
        return state;
    }

    static task<void> run(std::shared_ptr<impl> self, transport_connection transport, limits bounds)
    {
        try
        {
            auto driver = drive_pool_impl(*self, transport, bounds, nullptr, self->webtransport);
            co_await task_access::bind(std::move(driver), self->stop.token());
        }
        catch (...)
        {
            self->failure = std::current_exception();
        }
        self->retired = true;
        if (self->on_capacity)
        {
            self->on_capacity();
        }
        self->wake = {};
        for (const auto& job : self->jobs)
        {
            if (!job->done)
            {
                job->fail(self->failure);
            }
        }
        self->jobs.clear();
        self->driver_finished = true;
        self->finished.close();
        self->settings.close();
    }

    static task<http::response> reply(const std::shared_ptr<http::pool_request>& job)
    {
        auto result = co_await job->reply.receive();
        if (result)
        {
            co_return std::move(*result);
        }
        if (job->failure)
        {
            std::rethrow_exception(job->failure);
        }
        if (job->reschedule)
        {
            throw http::request_refused("HTTP/3 connection retired before request submission");
        }
        throw http::protocol_error("HTTP/3 connection closed before response");
    }

    static task<void> upload(http::stream_exchange& flow, http::request_stream& body)
    {
        if (body.upload)
        {
            for (auto chunk = co_await body.upload(); !chunk.empty(); chunk = co_await body.upload())
            {
                co_await flow.write(chunk);
            }
        }
        if (flow.declared && flow.remaining.value_or(0))
        {
            throw std::invalid_argument("HTTP/3 upload shorter than its declared length");
        }
        if (body.trailers)
        {
            flow.outgoing_trailers = body.trailers();
        }
        flow.finished = flow.write_finished = true;
        flow.resume = true;
        flow.wake();
    }

    static channel<http::response>& enable_streaming(
        const std::shared_ptr<impl>& self,
        http::pool_request& job,
        std::optional<std::size_t> content_length
    )
    {
        if (!job.outgoing.body.empty() || (self->body_limit && content_length > self->body_limit))
        {
            throw std::invalid_argument("invalid HTTP/3 streaming upload");
        }
        job.flow = std::make_shared<http::stream_exchange>(
            self->io,
            http::detail::streaming_function{},
            [owner = std::weak_ptr(self)]
            {
                if (const auto current = owner.lock())
                {
                    current->notify();
                }
            },
            self->body_limit
        );
        job.flow->started = true;
        job.flow->declared = content_length;
        job.flow->remaining = content_length ? content_length : self->body_limit;
        return job.flow->response_head.emplace(self->io, 1);
    }

    static void check_request(const std::shared_ptr<impl>& self)
    {
        if (!self || io_context::current() != &self->io || self->retired || self->closing || self->drain_requested)
        {
            throw std::logic_error("HTTP/3 connection is unavailable on this context");
        }
        if (self->issued >= self->request_limit)
        {
            throw std::logic_error("HTTP/3 connection request limit");
        }
    }

    struct client_tunnel
    {
        std::weak_ptr<impl> owner;
        std::shared_ptr<http::pool_request> job;
        http::stream_exchange::tunnel_stream stream;

        client_tunnel(const std::shared_ptr<impl>& session, std::shared_ptr<http::pool_request> value)
            : owner(session)
            , job(std::move(value))
            , stream{*job->flow, session->io}
        {
        }

        client_tunnel(client_tunnel&&) noexcept = default;

        ~client_tunnel()
        {
            close();
        }

        task<std::size_t> read_some(std::span<std::byte> bytes)
        {
            return stream.read_some(bytes);
        }

        task<void> write_all(std::span<const std::byte> bytes)
        {
            return stream.write_all(bytes);
        }

        task<void> shutdown_write()
        {
            return stream.shutdown_write();
        }

        io_context& context() const noexcept
        {
            return stream.context();
        }

        void close() noexcept
        {
            if (job && !job->done && !std::exchange(job->abandoned, true))
            {
                stream.close();
                if (const auto session = owner.lock())
                {
                    session->notify();
                }
            }
        }
    };

    static task<std::pair<std::optional<http::tunnel>, std::shared_ptr<http::detail::datagram_inbox>>> connect_tunnel(
        std::shared_ptr<impl> self,
        http::request outgoing,
        bool datagrams = false,
        http::response* forwarded = nullptr,
        const http::streamed_response_handler& receive = {},
        const http::response_head_handler& informational = {}
    )
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (outgoing.method != "CONNECT")
        {
            throw std::invalid_argument("HTTP/3 tunnel requires CONNECT");
        }
        auto job = std::make_shared<http::pool_request>(self->io, std::move(outgoing), self->authority);
        auto& response_head = enable_streaming(self, *job, {});
        if (informational)
        {
            job->informational.emplace(self->io, http::stream_exchange::max_informational);
        }
        if (datagrams)
        {
            job->flow->datagrams = std::make_shared<http::detail::datagram_inbox>(self->io);
            if (job->outgoing.connect_protocol == "connect-ip")
            {
                // ADDRESS_ASSIGN and ROUTE_ADVERTISEMENT follow the response at once (RFC 9484 section 4.7): keep
                // them for the tunnel, which observes capsules only after open_datagrams returns.
                http::datagram_access::hold_capsules(
                    *job->flow->datagrams,
                    [](std::uint64_t type) { return type >= 1 && type <= 3; }
                );
            }
        }
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        client_tunnel stream(self, job);
        co_await job->deliver_informational(informational);
        auto head = co_await response_head.receive();
        if (!head)
        {
            (void)co_await reply(job);
            throw http::protocol_error("HTTP/3 tunnel ended before its response head");
        }
        if (head->status >= 300)
        {
            if (forwarded)
            {
                auto& flow = *job->flow;
                if (!flow.closed)
                {
                    co_await flow.finish_output({});
                }
                if (receive)
                {
                    co_await flow.deliver_response(*head, receive);
                }
                *forwarded = co_await reply(job);
                forwarded->trailers = std::move(flow.trailers);
                co_return std::pair{std::optional<http::tunnel>{}, job->flow->datagrams};
            }
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "HTTP/3 CONNECT returned " + std::to_string(head->status)
            );
        }
        if (datagrams)
        {
            // CONNECT-UDP and WebTransport imply the Capsule Protocol; other upgrade tokens must say so.
            const auto& protocol = job->outgoing.connect_protocol;
            http::datagram_access::validate(
                *head,
                protocol != "connect-udp" && !webtransport_wire::is_protocol(protocol)
            );
        }
        if (forwarded)
        {
            *forwarded = std::move(*head);
        }
        co_return std::pair{std::optional{http::tunnel::own(std::move(stream))}, job->flow->datagrams};
    }

    static task<http::tunnel> open_bytes(std::shared_ptr<impl> self, http::request request)
    {
        auto opened = co_await connect_tunnel(std::move(self), std::move(request));
        co_return http::require_open_tunnel(std::move(opened.first));
    }

    static task<std::pair<http::response, std::optional<http::tunnel>>> open_forwarded(
        std::shared_ptr<impl> self,
        http::request request,
        http::streamed_response_handler receive,
        http::response_head_handler informational
    )
    {
        http::response head;
        auto opened =
            co_await connect_tunnel(std::move(self), std::move(request), false, &head, receive, informational);
        co_return std::pair{std::move(head), std::move(opened.first)};
    }

    static task<http::datagram_tunnel> open_packets(std::shared_ptr<impl> self, http::request request)
    {
        http::datagram_access::prepare(request);
        auto opened = co_await connect_tunnel(std::move(self), std::move(request), true);
        co_return http::datagram_access::bind(http::require_open_tunnel(std::move(opened.first)), opened.second);
    }

    static task<std::pair<http::response, std::optional<http::datagram_tunnel>>> open_session(
        std::shared_ptr<impl> self,
        http::request request
    )
    {
        http::response head;
        auto opened = co_await connect_tunnel(std::move(self), std::move(request), true, &head);
        if (!opened.first)
        {
            co_return std::pair{std::move(head), std::optional<http::datagram_tunnel>{}};
        }
        co_return std::pair{
            std::move(head),
            std::optional{http::datagram_access::bind(std::move(*opened.first), opened.second)}
        };
    }

    static task<http::response> exchange(std::shared_ptr<impl> self, http::request message, http::request_stream body)
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (!body.receive && (body.upload || body.content_length || body.trailers || message.method == "CONNECT"))
        {
            throw std::invalid_argument("HTTP/3 streaming requires a response handler");
        }
        const auto job = std::make_shared<http::pool_request>(self->io, std::move(message), self->authority);
        if (body.receive)
        {
            enable_streaming(self, *job, body.content_length);
            job->upload.emplace();
        }
        if (body.informational)
        {
            job->informational.emplace(self->io, http::stream_exchange::max_informational);
        }
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        try
        {
            if (!job->flow)
            {
                co_await job->deliver_informational(body.informational);
                co_return co_await reply(job);
            }
            auto& flow = *job->flow;
            co_return co_await with_task_group(
                [&](task_group& group) -> task<http::response>
                {
                    flow.cancellation.link(group.token());
                    auto& stop = *job->upload;
                    stop.link(flow.cancellation.token());
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                auto sender = upload(flow, body);
                                co_await task_access::bind(std::move(sender), stop.token());
                            }
                            catch (const std::system_error& error)
                            {
                                if (error.code() != std::errc::operation_canceled
                                    || (!job->upload_stopped && !job->done && (!flow.closed || !flow.eof)))
                                {
                                    throw;
                                }
                            }
                        }
                    );
                    co_await job->deliver_informational(body.informational);
                    auto head = co_await flow.response_head->receive();
                    if (head)
                    {
                        co_await flow.deliver_response(*head, body.receive);
                    }
                    auto result = co_await reply(job);
                    result.trailers = std::move(flow.trailers);
                    co_return result;
                }
            );
        }
        catch (...)
        {
            job->abandoned = true;
            self->notify();
            if (job->failure)
            {
                std::rethrow_exception(job->failure);
            }
            if (job->reschedule)
            {
                throw http::request_refused("HTTP/3 connection retired before request submission");
            }
            throw;
        }
    }

    static task<void> drain(std::shared_ptr<impl> self)
    {
        if (!self || io_context::current() != &self->io)
        {
            throw std::logic_error("HTTP/3 connection used outside its context");
        }
        self->drain_requested = true;
        self->notify();
        std::exception_ptr interrupted;
        try
        {
            (void)co_await self->finished.receive();
        }
        catch (const std::system_error&)
        {
            interrupted = std::current_exception();
        }
        if (interrupted)
        {
            // The caller stopped waiting, by cancellation or a deadline, which a peer with a long round trip can
            // outlast. Close at once instead: the CONNECTION_CLOSE must still leave before the call completes.
            co_await shield(close_now(self));
            std::rethrow_exception(interrupted);
        }
        if (self->failure)
        {
            std::rethrow_exception(self->failure);
        }
    }

    static task<void> wait_finished(std::shared_ptr<impl> self)
    {
        (void)co_await self->finished.receive();
    }

    // Ends the drain at once without cancelling the driver, which then sends the CONNECTION_CLOSE and finishes.
    // Waits for that at most one more linger.
    static task<void> close_now(std::shared_ptr<impl> self)
    {
        if (self->driver_finished)
        {
            co_return;
        }
        self->retired = true;
        self->idle_timer.cancel();
        self->closing = true;
        self->notify();
        try
        {
            co_await with_deadline(deadline::after(self->close_linger), wait_finished(self));
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the caller's own interruption propagates
        {
        }
    }

    std::optional<std::size_t> body_limit;
    bool driver_finished = false;
    bool webtransport = false;
};

connection::connection(transport_connection transport, std::string authority, limits bounds)
    : state_(impl::start(std::move(transport), std::move(authority), bounds))
{
}

connection::connection(std::shared_ptr<impl> state) noexcept
    : state_(std::move(state))
{
}

connection::connection(connection&& other) noexcept = default;

connection& connection::operator=(connection&& other) noexcept
{
    if (this != &other)
    {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}

connection::~connection()
{
    close();
}

task<http::response> connection::request(http::request outgoing)
{
    return impl::exchange(state_, std::move(outgoing), {});
}

task<http::response> connection::request(http::request outgoing, http::request_stream body)
{
    return impl::exchange(state_, std::move(outgoing), std::move(body));
}

task<http::tunnel> connection::open_tunnel(http::request outgoing)
{
    return impl::open_bytes(state_, std::move(outgoing));
}

task<http::datagram_tunnel> connection::open_datagrams(http::request outgoing)
{
    return impl::open_packets(state_, std::move(outgoing));
}

task<void> connection::close_gracefully()
{
    return impl::drain(state_);
}

void connection::close() noexcept
{
    if (state_ && !state_->driver_finished)
    {
        state_->close();
        state_->cancel();
    }
}

bool connection::is_open() const noexcept
{
    return state_ && !state_->retired && !state_->closing && !state_->drain_requested;
}

task<void> connection_access::settings(connection& client)
{
    const auto& state = *client.state_;
    (void)co_await client.state_->settings.receive();
    if (!state.settings_ready)
    {
        if (state.failure)
        {
            std::rethrow_exception(state.failure);
        }
        throw http::protocol_error("HTTP/3 connection closed before SETTINGS");
    }
}

std::optional<std::size_t> connection_access::capacity(const connection& client) noexcept
{
    const auto& state = *client.state_;
    if (!client.is_open() || state.issued >= state.request_limit)
    {
        return std::nullopt;
    }
    return state.peer_capacity;
}

void connection_access::observe_capacity(connection& client, std::function<void()> observer)
{
    client.state_->on_capacity = std::move(observer);
}

bool connection_access::extended_connect(const connection& client) noexcept
{
    return client.state_->extended_connect;
}

task<std::pair<http::response, std::optional<http::tunnel>>> connection_access::open_tunnel(
    connection& client,
    http::request request,
    http::streamed_response_handler receive,
    http::response_head_handler informational
)
{
    return connection::impl::open_forwarded(
        client.state_,
        std::move(request),
        std::move(receive),
        std::move(informational)
    );
}

connection connection_access::webtransport_client(transport_connection transport, std::string authority, limits bounds)
{
    return connection(connection::impl::start(std::move(transport), std::move(authority), bounds, true));
}

task<std::pair<http::response, std::optional<http::datagram_tunnel>>> connection_access::open_webtransport(
    connection& client,
    http::request request
)
{
    return connection::impl::open_session(client.state_, std::move(request));
}

handed_off_connection::handed_off_connection(transport_connection connection, std::vector<quic::stream> retained)
    : transport_(std::move(connection))
    , retained_(std::move(retained))
{
}

handed_off_connection::handed_off_connection(transport_connection* borrowed, std::vector<quic::stream> retained)
    : borrowed_(borrowed)
    , retained_(std::move(retained))
{
}

handed_off_connection& handed_off_connection::operator=(handed_off_connection&& other) noexcept
{
    if (this != &other)
    {
        for (auto& stream : retained_)
        {
            pace::quic::detail::driver::park(stream);
        }
        transport_ = std::move(other.transport_);
        borrowed_ = std::exchange(other.borrowed_, nullptr);
        retained_ = std::move(other.retained_);
    }
    return *this;
}

handed_off_connection::~handed_off_connection()
{
    // HTTP/3's critical streams stay open as long as the connection does: a reset one would close it.
    for (auto& stream : retained_)
    {
        pace::quic::detail::driver::park(stream);
    }
}

namespace detail
{
struct handoff_access
{
    static handed_off_connection own(transport_connection transport, std::vector<quic::stream> retained)
    {
        return {std::move(transport), std::move(retained)};
    }

    static handed_off_connection borrow(transport_connection& transport, std::vector<quic::stream> retained)
    {
        return {&transport, std::move(retained)};
    }
};
} // namespace detail

task<http::response> exchange_proxied(
    transport_connection& transport,
    const std::string& authority,
    http::request outgoing,
    limits bounds
)
{
    session state(transport.context(), false, bounds, datagrams_negotiated(transport));
    std::vector<http::request> requests;
    requests.push_back(std::move(outgoing));
    auto replies = co_await run_client(state, transport, authority, std::move(requests), false);
    transport.close(wire::no_error);
    co_return std::move(replies.front());
}

task<void> drive_transport_pool(http::pool_connection& pool, transport_connection& transport, limits bounds)
{
    return drive_pool_impl(pool, transport, bounds);
}

task<std::vector<http::response>> async_exchange(
    transport_connection transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds
)
{
    session state(transport.context(), false, bounds, datagrams_negotiated(transport));
    co_return co_await run_client(state, transport, std::move(authority), std::move(requests), false);
}

namespace
{
// The exchange of exchange_for_handoff; `transport` stays the caller's, and a 2xx response leaves it open.
task<std::pair<http::response, std::vector<quic::stream>>> exchange_switch(
    transport_connection& transport,
    std::string authority,
    http::request outgoing,
    limits bounds
)
{
    // Offering HTTP Datagrams starts a peer's HTTP/3 reader on the application's QUIC DATAGRAM queue.
    // Neither end of a handoff should read that queue, even while the response is in flight.
    session state(transport.context(), false, bounds, false);
    state.read_datagrams = false;
    std::vector<http::request> requests;
    requests.push_back(std::move(outgoing));
    auto replies = co_await run_client(state, transport, std::move(authority), std::move(requests), true);
    auto& response = replies.front();
    std::vector<quic::stream> retained;
    if (response.status >= 200 && response.status < 300)
    {
        retained = state.take_streams();
    }
    else
    {
        co_await pace::quic::detail::driver::close_flushed(transport, wire::no_error);
    }
    co_return std::make_pair(std::move(response), std::move(retained));
}

// The serving of serve_for_handoff (server_mode::handoff) and serve_until_handoff: whether the connection passes to
// the application, with the streams it keeps. Otherwise the connection is closed.
task<std::optional<std::vector<quic::stream>>> serve_switch(
    transport_connection& transport,
    http::handler handle,
    server_options options,
    server_mode mode
)
{
    validate_server_options(options);
    auto bounds = options.bounds;
    if (mode == server_mode::handoff)
    {
        bounds.max_requests_per_connection = std::min<std::size_t>(bounds.max_requests_per_connection, 1);
    }
    else if (options.webtransport)
    {
        throw std::invalid_argument("HTTP/3 serve_until_handoff does not offer WebTransport");
    }
    // As in exchange_switch, reserve QUIC DATAGRAMs for the application. Before a switch, datagram tunnels
    // served by serve_until_handoff use capsules on the request stream.
    session state(transport.context(), true, bounds, false);
    state.read_datagrams = false;
    if (mode == server_mode::until_handoff)
    {
        state.idle_timeout = options.idle_timeout;
    }
    state.request_timeout = options.request_timeout;
    state.send_timeout = options.send_timeout;
    if (co_await run_server(state, transport, std::move(handle), mode, std::move(options.on_error)))
    {
        co_return state.take_streams();
    }
    co_await pace::quic::detail::driver::close_flushed(transport, wire::no_error);
    co_return std::nullopt;
}
} // namespace

task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport,
    std::string authority,
    http::request outgoing,
    limits bounds
)
{
    auto [response, retained] = co_await exchange_switch(transport, std::move(authority), std::move(outgoing), bounds);
    std::optional<handed_off_connection> next;
    if (response.status >= 200 && response.status < 300)
    {
        next = detail::handoff_access::own(std::move(transport), std::move(retained));
    }
    co_return std::make_pair(std::move(response), std::move(next));
}

task<std::pair<http::response, std::optional<handed_off_connection>>> detail::exchange_for_handoff(
    transport_connection& transport,
    std::string authority,
    http::request outgoing,
    limits bounds
)
{
    auto [response, retained] = co_await exchange_switch(transport, std::move(authority), std::move(outgoing), bounds);
    std::optional<handed_off_connection> next;
    if (response.status >= 200 && response.status < 300)
    {
        next = handoff_access::borrow(transport, std::move(retained));
    }
    co_return std::make_pair(std::move(response), std::move(next));
}

task<void> serve_drainable_connection(
    transport_connection transport,
    http::handler handle,
    server_options options,
    http::drain_signal* drain
)
{
    co_await serve_drainable_borrowed(transport, std::move(handle), options, drain);
}

task<void> serve_drainable_borrowed(
    transport_connection& transport,
    http::handler handle,
    server_options options,
    http::drain_signal* drain
)
{
    validate_server_options(options);
    session state(transport.context(), true, options.bounds, datagrams_negotiated(transport), options.webtransport);
    state.idle_timeout = options.idle_timeout;
    state.request_timeout = options.request_timeout;
    state.send_timeout = options.send_timeout;
    co_await run_server(state, transport, std::move(handle), server_mode::serve, std::move(options.on_error), drain);
}

task<void> serve_connection(transport_connection transport, http::handler handle, server_options options)
{
    return serve_drainable_connection(std::move(transport), std::move(handle), std::move(options), nullptr);
}

task<void> detail::serve_connection(transport_connection& transport, http::handler handle, server_options options)
{
    return serve_drainable_borrowed(transport, std::move(handle), std::move(options), nullptr);
}

task<std::optional<handed_off_connection>> serve_for_handoff(
    transport_connection transport,
    http::handler handle,
    server_options options
)
{
    auto retained = co_await serve_switch(transport, std::move(handle), options, server_mode::handoff);
    if (!retained)
    {
        co_return std::nullopt;
    }
    co_return detail::handoff_access::own(std::move(transport), std::move(*retained));
}

task<std::optional<handed_off_connection>> detail::serve_for_handoff(
    transport_connection& transport,
    http::handler handle,
    server_options options
)
{
    auto retained = co_await serve_switch(transport, std::move(handle), options, server_mode::handoff);
    if (!retained)
    {
        co_return std::nullopt;
    }
    co_return handoff_access::borrow(transport, std::move(*retained));
}

task<std::optional<handed_off_connection>> serve_until_handoff(
    transport_connection transport,
    http::handler handle,
    server_options options
)
{
    auto retained = co_await serve_switch(transport, std::move(handle), options, server_mode::until_handoff);
    if (!retained)
    {
        co_return std::nullopt;
    }
    co_return detail::handoff_access::own(std::move(transport), std::move(*retained));
}

task<std::optional<handed_off_connection>> detail::serve_until_handoff(
    transport_connection& transport,
    http::handler handle,
    server_options options
)
{
    auto retained = co_await serve_switch(transport, std::move(handle), options, server_mode::until_handoff);
    if (!retained)
    {
        co_return std::nullopt;
    }
    co_return handoff_access::borrow(transport, std::move(*retained));
}

task<void> serve(transport_listener& listener, http::handler handle, server_options options)
{
    validate_server_options(options);
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            const auto token = co_await this_task::cancellation();
            for (;;)
            {
                try
                {
                    (void)group.spawn(isolated(co_await quic::detail::driver::accept(listener), handle, options));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor)
                    {
                        co_return;
                    }
                    // accept() returns completed handshakes only, so one slow peer cannot hold this loop.
                    // A per-peer error still must not stop the listener; an engine failure propagates.
                    if (error.code() == std::errc::protocol_error || error.code() == std::errc::connection_aborted
                        || error.code() == std::errc::timed_out)
                    {
                        // An expired deadline on this task also reports timed_out. Every later accept
                        // would fail the same way without suspending, so it must end the loop.
                        token.throw_if_cancelled();
                        if (listener.is_open())
                        {
                            continue;
                        }
                        // A peer may reject the handshake while another thread stops
                        // the server. Finish normally after that shutdown request.
                        if (listener.context().stopped())
                        {
                            co_return;
                        }
                    }
                    throw;
                }
            }
        }
    );
}

namespace
{
// Counts a connection of serve_drained until it ends.
task<void> tracked(
    task<void> work,
    std::size_t& open,
    const std::function<void()>& ended,
    http::detail::connection_counts* counts
)
{
    struct active_connection
    {
        explicit active_connection(http::detail::connection_counts* counters)
            : counts(counters)
        {
            if (counts)
            {
                counts->quic_active.fetch_add(1, std::memory_order_relaxed);
                counts->quic_accepted.fetch_add(1, std::memory_order_relaxed);
            }
        }

        active_connection(const active_connection&) = delete;
        active_connection& operator=(const active_connection&) = delete;

        http::detail::connection_counts* counts;

        ~active_connection()
        {
            if (counts)
            {
                counts->quic_active.fetch_sub(1, std::memory_order_relaxed);
            }
        }
    } active{counts};

    co_await std::move(work);
    --open;
    ended();
}
} // namespace

task<void> serve_drained(
    transport_listener& listener,
    http::handler handle,
    server_options options,
    http::drain_signal& drain
)
{
    validate_server_options(options);
    std::size_t open = 0;
    cancellation_source stop_accepting;
    const std::function<void()> check = [&]
    {
        if (drain.requested() && open == 0)
        {
            (void)stop_accepting.request_cancellation();
        }
    };
    auto subscription = drain.subscribe(check);
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            const auto token = co_await this_task::cancellation();
            for (;;)
            {
                check();
                try
                {
                    auto connection =
                        co_await with_cancellation(stop_accepting.token(), quic::detail::driver::accept(listener));
                    ++open;
                    (void)group.spawn(
                        tracked(isolated(std::move(connection), handle, options, &drain), open, check, drain.counts)
                    );
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor)
                    {
                        co_return;
                    }
                    if (error.code() == std::errc::protocol_error || error.code() == std::errc::connection_aborted
                        || error.code() == std::errc::timed_out)
                    {
                        token.throw_if_cancelled();
                        if (listener.is_open())
                        {
                            if (drain.counts && !drain.requested())
                            {
                                drain.counts->quic_accept_errors.fetch_add(1, std::memory_order_relaxed);
                            }
                            continue;
                        }
                        if (listener.context().stopped())
                        {
                            co_return;
                        }
                    }
                    throw;
                }
            }
        }
    );
}
} // namespace pace::http3
#endif
