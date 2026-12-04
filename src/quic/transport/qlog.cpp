#include "quic/transport/state.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace pace::quic::trace
{
qlog::qlog(writer_factory open)
    : factory_(std::move(open))
{
}

qlog qlog::directory(std::filesystem::path dir)
{
    return qlog(
        [dir = std::move(dir)](std::string_view name) -> writer
        {
            const std::filesystem::path basename(name);
            if (basename.empty() || basename.has_parent_path() || basename.has_root_path() || basename == "."
                || basename == "..")
            {
                return {};
            }
            auto path = dir / basename;
#ifdef _WIN32
            auto* handle = _wfopen(path.c_str(), L"wbx");
#else
            auto* handle = std::fopen(path.c_str(), "wbx");
#endif
            if (!handle)
            {
                return {};
            }
            auto file = std::shared_ptr<std::FILE>(handle, std::fclose);
            return [file](std::string_view record)
            {
                if (std::fwrite(record.data(), 1, record.size(), file.get()) != record.size()
                    || std::fflush(file.get()))
                {
                    throw std::system_error(std::make_error_code(std::errc::io_error), "qlog file write failed");
                }
            };
        }
    );
}

qlog qlog::streams(stream_factory open)
{
    return qlog(
        [open = std::move(open)](std::string_view filename) -> writer
        {
            auto stream = open(filename);
            if (!stream)
            {
                return {};
            }
            return [stream](std::string_view record)
            {
                stream->write(record.data(), static_cast<std::streamsize>(record.size()));
                if (!*stream)
                {
                    throw std::system_error(std::make_error_code(std::errc::io_error), "qlog stream write failed");
                }
            };
        }
    );
}

qlog::writer qlog::open(std::string_view name) const
{
    if (factory_)
    {
        return factory_(name);
    }
    if (const char* dir = std::getenv("QLOGDIR"); dir && *dir)
    {
        return directory(dir).open(name);
    }
    return {};
}
} // namespace pace::quic::trace

namespace pace::quic::detail
{
namespace
{
std::string hex(bytes data)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (auto b : data)
    {
        out += digits[as_uint(b) >> 4];
        out += digits[as_uint(b) & 15];
    }
    return out;
}

std::string json_quote(std::string_view s)
{
    std::string out = "\"";
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned char c : s)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
        }
        if (c < 32)
        {
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        }
        else
        {
            out += static_cast<char>(c);
        }
    }
    return out + '"';
}

// Locale-independent, with microsecond resolution on the millisecond qlog clock.
std::string milliseconds(micros duration)
{
    const auto n = duration.count();
    return std::to_string(n / 1000) + "." + std::to_string(1000 + n % 1000).substr(1);
}

std::string wall_clock_time()
{
    using namespace std::chrono;
    const auto now = floor<std::chrono::milliseconds>(system_clock::now());
    const auto day = floor<days>(now);
    const year_month_day date{day};
    const hh_mm_ss time{now - day};
    std::array<char, 32> iso{};
    std::snprintf(
        iso.data(),
        iso.size(),
        "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ",
        static_cast<int>(date.year()),
        static_cast<unsigned>(date.month()),
        static_cast<unsigned>(date.day()),
        static_cast<int>(time.hours().count()),
        static_cast<int>(time.minutes().count()),
        static_cast<int>(time.seconds().count()),
        static_cast<int>(time.subseconds().count())
    );
    return iso.data();
}

class object
{
public:
    void field(std::string_view key, std::string_view json)
    {
        if (!fields_.empty())
        {
            fields_ += ',';
        }
        fields_ += json_quote(key);
        fields_ += ':';
        fields_ += json;
    }

    void number(std::string_view key, std::uint64_t n)
    {
        field(key, std::to_string(n));
    }

    void string(std::string_view key, std::string_view s)
    {
        field(key, json_quote(s));
    }

    std::string json() const
    {
        return '{' + fields_ + '}';
    }

private:
    std::string fields_;
};

void path_counters(object& data, std::uint32_t id, const packet_counts& counts)
{
    data.number("path_id", id);
    data.number("packets_sent", counts.packets_sent);
    data.number("packets_received", counts.packets_received);
    data.number("packets_lost", counts.packets_lost);
    data.number("bytes_sent", counts.bytes_sent);
    data.number("bytes_received", counts.bytes_received);
}

std::string endpoint(const udp::endpoint& ep, bytes cid)
{
    object addr;
    object info;
    addr.string("ip", ep.address);
    addr.number("port", ep.port);
    info.field(ep.address.find(':') == std::string::npos ? "address_v4" : "address_v6", addr.json());
    if (!cid.empty())
    {
        info.field("connection_ids", "[" + json_quote(hex(cid)) + "]");
    }
    return info.json();
}

void error_code(object& data, std::string_view field, std::uint64_t code, bool app)
{
    constexpr std::array errors{
        "no_error",
        "internal_error",
        "connection_refused",
        "flow_control_error",
        "stream_limit_error",
        "stream_state_error",
        "final_size_error",
        "frame_encoding_error",
        "transport_parameter_error",
        "connection_id_limit_error",
        "protocol_violation",
        "invalid_token",
        "application_error",
        "crypto_buffer_exceeded",
        "key_update_error",
        "aead_limit_reached",
        "no_viable_path"
    };
    if (!app && code < errors.size())
    {
        data.string(field, errors[code]);
    }
    else if (!app && code >= 0x100 && code <= 0x1ff)
    {
        std::array low{static_cast<std::byte>(code)};
        data.string(field, "crypto_error_0x1" + hex(low));
    }
    else
    {
        data.string(field, "unknown");
        data.number("error_code", code);
    }
}

std::string frame_json(const wire::frame& f, std::size_t size)
{
    object frame;
    object raw;
    raw.number("length", size);
    std::string_view type;
    if (wire::multipath_frame(f.type))
    {
        frame.number("path_id", f.path_id);
    }
    if (f.type >= 8 && f.type <= 15)
    {
        type = "stream";
        frame.number("stream_id", f.id);
        frame.number("offset", f.offset);
        frame.field("fin", f.fin ? "true" : "false");
        raw.number("payload_length", f.data.size());
    }
    else
    {
        switch (f.type)
        {
            case 0:
                type = "padding";
                break;
            case 1:
                type = "ping";
                break;
            case wire::path_ack:
            case wire::path_ack_ecn:
            case 2:
            case 3:
            {
                type = f.type >= wire::path_ack ? "path_ack" : "ack";
                std::string ranges = "[";
                for (auto range : f.ranges)
                {
                    if (ranges.size() > 1)
                    {
                        ranges += ',';
                    }
                    ranges += '[' + std::to_string(range.first) + ',' + std::to_string(range.last) + ']';
                }
                frame.field("acked_ranges", ranges + ']');
                if (f.type == 3 || f.type == wire::path_ack_ecn)
                {
                    frame.number("ect0", f.ecn[0]);
                    frame.number("ect1", f.ecn[1]);
                    frame.number("ce", f.ecn[2]);
                }
                break;
            }
            case 4:
            case 5:
                type = f.type == 4 ? "reset_stream" : "stop_sending";
                frame.number("stream_id", f.id);
                error_code(frame, "error", f.value, true);
                if (f.type == 4)
                {
                    frame.number("final_size", f.offset);
                }
                break;
            case 6:
                type = "crypto";
                frame.number("offset", f.offset);
                raw.number("payload_length", f.data.size());
                break;
            case 7:
                type = "new_token";
                frame.field("token", R"({"type":"resumption"})");
                break;
            case 0x10:
            case 0x11:
                type = f.type == 0x10 ? "max_data" : "max_stream_data";
                if (f.type == 0x11)
                {
                    frame.number("stream_id", f.id);
                }
                frame.number("maximum", f.value);
                break;
            case 0x12:
            case 0x13:
            case 0x16:
            case 0x17:
                type = f.type < 0x16 ? "max_streams" : "streams_blocked";
                frame.string("stream_type", f.type & 1 ? "unidirectional" : "bidirectional");
                frame.number(f.type < 0x16 ? "maximum" : "limit", f.value);
                break;
            case 0x14:
            case 0x15:
                type = f.type == 0x14 ? "data_blocked" : "stream_data_blocked";
                if (f.type == 0x15)
                {
                    frame.number("stream_id", f.id);
                }
                frame.number("limit", f.value);
                break;
            case wire::path_abandon:
                type = "path_abandon";
                frame.number("error_code", f.value);
                break;
            case wire::path_status_backup:
            case wire::path_status_available:
                type = f.type == wire::path_status_backup ? "path_status_backup" : "path_status_available";
                frame.number("sequence_number", f.value);
                break;
            case wire::max_path_id:
                type = "max_path_id";
                break;
            case wire::paths_blocked:
                type = "paths_blocked";
                break;
            case wire::path_cids_blocked:
                type = "path_cids_blocked";
                frame.number("next_sequence_number", f.value);
                break;
            case wire::path_new_cid:
            case 0x18:
                type = f.type == 0x18 ? "new_connection_id" : "path_new_connection_id";
                frame.number("sequence_number", f.id);
                frame.number("retire_prior_to", f.value);
                frame.string("connection_id", hex(f.data));
                break;
            case wire::path_retire_cid:
            case 0x19:
                type = f.type == 0x19 ? "retire_connection_id" : "path_retire_connection_id";
                frame.number("sequence_number", f.value);
                break;
            case 0x1a:
            case 0x1b:
                type = f.type == 0x1a ? "path_challenge" : "path_response";
                frame.string("data", hex(f.data));
                break;
            case 0x1c:
            case 0x1d:
                type = "connection_close";
                frame.string("error_space", f.type == 0x1c ? "transport" : "application");
                error_code(frame, "error", f.value, f.type == 0x1d);
                if (f.type == 0x1c)
                {
                    frame.number("trigger_frame_type", f.id);
                }
                break;
            case 0x1e:
                type = "handshake_done";
                break;
            case 0x30:
            case 0x31:
                type = "datagram";
                raw.number("payload_length", f.data.size());
                break;
            default:
                type = "unknown";
                frame.number("frame_type_bytes", f.type);
        }
    }
    frame.string("frame_type", type);
    frame.field("raw", raw.json());
    return frame.json();
}
} // namespace

std::unique_ptr<qlog_trace> qlog_trace::start(const connection_state& c)
{
    const auto& destination = c.owner->config->log_destination;
    if (!destination)
    {
        return {};
    }
    auto log = std::make_unique<qlog_trace>();
    const std::string side = c.server() ? "server" : "client";
    const auto group = hex(c.original);
    const auto filename = group + "-" + side + "-" + hex(c.source) + ".sqlog";
    try
    {
        log->write_ = destination->open(filename);
    }
    catch (...)
    {
        return {};
    }
    if (!log->write_)
    {
        return {};
    }
    object common;
    object trace;
    object file;
    common.string("group_id", group);
    common.string("time_format", "relative_to_epoch");
    object reference;
    reference.string("clock_type", "monotonic");
    reference.string("epoch", "unknown");
    log->epoch_ = clock::now();
    reference.string("wall_clock_time", wall_clock_time());
    common.field("reference_time", reference.json());

    trace.field("common_fields", common.json());
    trace.field("vantage_point", "{\"type\":" + json_quote(side) + "}");
    log->multipath_schema_ = c.owner->config->initial_max_path_id.has_value();
    trace.field(
        "event_schemas",
        log->multipath_schema_ ? R"(["urn:ietf:params:qlog:events:quic-14","urn:pace:qlog:multipath-1"])"
                               : R"(["urn:ietf:params:qlog:events:quic-14"])"
    );
    file.string("file_schema", "urn:ietf:params:qlog:file:sequential");
    file.string("serialization_format", "application/qlog+json-seq");
    file.field("trace", trace.json());
    log->record(file.json());
    auto local_address = c.primary_port().local(c.primary_port().state.get());
    const auto local = endpoint(local_address, c.source);
    const auto remote = endpoint(c.peer, c.destination);
    object started;
    started.field("local", local);
    started.field("remote", remote);
    log->event("connection_started", started.json());
    log->assign_tuple(local_address, c.peer);
    return log;
}

std::size_t qlog_trace::assign_tuple(const udp::endpoint& local, const udp::endpoint& peer)
{
    auto [it, added] = tuples_.try_emplace(
        {{local.address, local.port, local.scope_id}, {peer.address, peer.port, peer.scope_id}},
        tuples_.size()
    );
    if (added)
    {
        object tuple;
        tuple.string("tuple_id", std::to_string(it->second));
        tuple.field("tuple_local", endpoint(local, {}));
        tuple.field("tuple_remote", endpoint(peer, {}));
        event("tuple_assigned", tuple.json(), it->second);
    }
    return it->second;
}

std::optional<std::size_t> qlog_trace::known_tuple(const udp::endpoint& local, const udp::endpoint& peer) const
{
    const auto it =
        tuples_.find({{local.address, local.port, local.scope_id}, {peer.address, peer.port, peer.scope_id}});
    return it == tuples_.end() ? std::nullopt : std::optional(it->second);
}

void qlog_trace::unauthenticated_drop(
    kind level,
    std::size_t size,
    std::string_view trigger,
    std::optional<std::size_t> tuple,
    std::uint32_t path_id
)
{
    if (!drop_budget_)
    {
        return;
    }
    --drop_budget_;
    packet("packet_dropped", level, {}, size, {}, trigger, tuple, false, path_id);
}

void qlog_trace::multipath(std::uint32_t id, std::string_view state, std::optional<std::size_t> tuple)
{
    object d;
    if (!id && state == "negotiated")
    {
        multipath_negotiated_ = true;
        path_history_.erase(0); // Emit an initial congestion state with the newly negotiated path ID.
    }
    d.number("path_id", id);
    d.string("state", state);
    event("pace:path_state_updated", d.json(), tuple);
}

void qlog_trace::selection(
    std::uint32_t id,
    std::uint64_t pn,
    std::chrono::microseconds rtt,
    std::string_view policy,
    std::size_t tuple
)
{
    object d;
    d.number("path_id", id);
    d.number("packet_number", pn);
    d.number("smoothed_rtt_us", static_cast<std::uint64_t>(rtt.count()));
    d.string("policy", policy);
    event("pace:path_selected", d.json(), tuple);
}

void qlog_trace::switched(
    std::uint32_t old,
    std::uint32_t id,
    std::string_view reason,
    std::string_view policy,
    std::optional<std::size_t> tuple
)
{
    object d;
    d.number("old_path_id", old);
    d.number("path_id", id);
    d.string("reason", reason);
    d.string("policy", policy);
    event("pace:path_switched", d.json(), tuple);
}

void qlog_trace::migration(const udp::endpoint& local, const udp::endpoint& peer, std::string_view state)
{
    auto id = assign_tuple(local, peer);
    object data;
    data.string("new", state);
    data.string("tuple_id", std::to_string(id));
    event("migration_state_updated", data.json(), id);
}

void qlog_trace::record(std::string json)
{
    if (!write_)
    {
        return;
    }
    json.insert(json.begin(), '\x1e');
    json += '\n';
    try
    {
        write_(json);
    }
    catch (...)
    {
        write_ = {};
    } // A failing diagnostic sink must not close a QUIC connection.
}

void qlog_trace::event(std::string_view name, std::string_view data, std::optional<std::size_t> tuple)
{
    object e;
    e.field("time", milliseconds(std::chrono::duration_cast<micros>(clock::now() - epoch_)));
    e.string("name", (name.starts_with("pace:") ? "" : "quic:") + std::string(name));
    e.field("data", data);
    if (tuple)
    {
        e.string("tuple", std::to_string(*tuple));
    }
    record(e.json());
}

void qlog_trace::packet(
    std::string_view name,
    kind level,
    std::optional<std::uint64_t> number,
    std::size_t size,
    bytes payload,
    std::string_view trigger,
    std::optional<std::size_t> tuple,
    bool mtu_probe,
    std::uint32_t path_id
)
{
    if (name == "packet_received" && drop_budget_ < max_drop_budget)
    {
        ++drop_budget_;
    }
    constexpr std::array types{"initial", "0RTT", "handshake", "retry", "1RTT", "version_negotiation", "unknown"};
    object data;
    object header;
    object raw;
    header.string("packet_type", types[static_cast<unsigned>(level)]);
    if (level == kind::application && multipath_negotiated_)
    {
        header.number("path_id", path_id);
    }
    if (number)
    {
        header.number("packet_number", *number);
    }
    data.field("header", header.json());
    if (mtu_probe)
    {
        data.field("is_mtu_probe_packet", "true");
    }
    if (size)
    {
        raw.number("length", size);
        data.field("raw", raw.json());
    }
    if (!trigger.empty())
    {
        data.string("trigger", trigger);
    }
    if (!payload.empty())
    {
        std::string frames = "[";
        wire::reader reader{payload};
        try
        {
            while (!reader.rest.empty())
            {
                const auto before = reader.rest.size();
                auto f = wire::read_frame(reader, level);
                if (f.type == 0)
                {
                    auto end = std::ranges::find_if(reader.rest, [](auto b) { return b != std::byte{0}; });
                    reader.rest = reader.rest.subspan(static_cast<std::size_t>(end - reader.rest.begin()));
                }
                if (frames.size() > 1)
                {
                    frames += ',';
                }
                frames += frame_json(f, before - reader.rest.size());
            }
        }
        catch (const wire::error&) // NOLINT(bugprone-empty-catch): keep the frames parsed before the malformed one
        {
        }
        data.field("frames", frames + ']');
    }
    event(name, data.json(), tuple);
}

void qlog_trace::ecn_updated(
    std::size_t tuple,
    std::uint32_t id,
    std::string_view old,
    std::string_view state,
    std::string_view trigger
)
{
    object data;
    if (multipath_negotiated_)
    {
        data.number("path_id", id);
    }
    if (!old.empty())
    {
        data.string("old", old);
    }
    data.string("new", state);
    data.string("trigger", trigger);
    event("ecn_state_updated", data.json(), tuple);
}

void qlog_trace::mtu_updated(
    std::size_t tuple,
    std::uint32_t id,
    std::optional<std::size_t> old,
    std::size_t value,
    bool done
)
{
    object data;
    if (multipath_negotiated_)
    {
        data.number("path_id", id);
    }
    if (old)
    {
        data.number("old", *old);
    }
    data.number("new", value);
    data.field("done", done ? "true" : "false");
    event("mtu_updated", data.json(), tuple);
}

void qlog_trace::parameters(const wire::parameters& p, bool local)
{
    object d;
    d.string("initiator", local ? "local" : "remote");
    d.number("initial_max_data", p.max_data);
    d.number("initial_max_streams_bidi", p.max_bidi);
    d.number("initial_max_streams_uni", p.max_uni);
    d.number("initial_max_stream_data_bidi_remote", p.bidi_remote);
    d.number("initial_max_stream_data_bidi_local", p.bidi_local);
    d.number("initial_max_stream_data_uni", p.uni);
    d.number("max_idle_timeout", p.idle);
    d.number("max_udp_payload_size", p.max_udp);
    d.number("max_ack_delay", p.ack_delay);
    d.number("ack_delay_exponent", p.ack_exponent);
    d.number("active_connection_id_limit", p.cid_limit);
    d.number("max_datagram_frame_size", p.max_datagram_frame_size);
    if (multipath_schema_ && p.initial_max_path_id)
    {
        d.number("initial_max_path_id", *p.initial_max_path_id);
    }
    d.field("disable_active_migration", p.disable_migration ? "true" : "false");
    d.field("grease_quic_bit", p.grease ? "true" : "false");
    if (p.initial)
    {
        d.string("initial_source_connection_id", hex(*p.initial));
    }
    if (p.original)
    {
        d.string("original_destination_connection_id", hex(*p.original));
    }
    if (p.retry)
    {
        d.string("retry_source_connection_id", hex(*p.retry));
    }
    event("parameters_set", d.json());
}

void qlog_trace::key(kind level, bool server_secret, std::string_view trigger)
{
    constexpr std::array levels{"initial", "0rtt", "handshake", "", "1rtt"};
    object d;
    d.string(
        "key_type",
        std::string(server_secret ? "server_" : "client_") + levels[static_cast<unsigned>(level)] + "_secret"
    );
    d.string("trigger", trigger);
    if (level == kind::application)
    {
        auto& phase = generation_[server_secret];
        if (trigger != "tls")
        {
            ++phase;
        }
        d.number("key_phase", phase);
    }
    event("key_updated", d.json());
}

void qlog_trace::metrics(const connection_state& c, std::uint32_t id, clock::time_point sent)
{
    const auto stats = c.statistics_for(id);
    const auto& r = c.recovery_for(id);
    auto& history = path_history_[id];
    object d;
    if (multipath_negotiated_)
    {
        path_counters(d, id, r.traffic);
        history.last_counts = r.traffic;
    }
    d.number("congestion_window", stats.congestion_window);
    d.number("bytes_in_flight", stats.bytes_in_flight);
    const auto rate = std::min<std::uint64_t>(stats.pacing_rate, UINT64_MAX / 8);
    d.number("pacing_rate", rate * 8);
    d.number("pto_count", r.backoff);
    if (r.minimum != micros::max())
    {
        d.field("min_rtt", milliseconds(stats.min_rtt));
        d.field("smoothed_rtt", milliseconds(stats.smoothed_rtt));
        d.field("latest_rtt", milliseconds(stats.latest_rtt));
        d.field("rtt_variance", milliseconds(r.variance));
    }
    event("recovery_metrics_updated", d.json(), r.qlog_tuple);
    history.latest_processed_send = std::max(history.latest_processed_send, sent);
    const auto& binding = c.controller_for(id);
    const auto state = binding.congestion_state(binding.controller, history.latest_processed_send);
    if (!state.empty() && history.state != state)
    {
        object transition;
        if (multipath_negotiated_)
        {
            transition.number("path_id", id);
        }
        if (!history.state.empty())
        {
            transition.string("old", history.state);
        }
        transition.string("new", state);
        history.state = state;
        event("congestion_state_updated", transition.json(), r.qlog_tuple);
    }
}

void qlog_trace::flush_counters(const connection_state& c)
{
    if (!multipath_negotiated_)
    {
        return;
    }
    // ACK-only, validation and closing packets can change traffic without a controller update.
    auto emit = [&](std::uint32_t id, const path_recovery& r)
    {
        if (!r.qlog_tuple)
        {
            return;
        }
        auto& previous = path_history_[id].last_counts;
        if (previous != r.traffic)
        {
            object data;
            path_counters(data, id, r.traffic);
            event("recovery_metrics_updated", data.json(), r.qlog_tuple);
            previous = r.traffic;
        }
    };
    emit(0, c);
    for (const auto& [id, route] : c.paths)
    {
        emit(id, route.recovery);
    }
}

void qlog_trace::closed(
    std::string_view initiator,
    std::string_view trigger,
    std::optional<std::uint64_t> code,
    bool application
)
{
    object d;
    d.string("initiator", initiator);
    d.string("trigger", trigger);
    if (code)
    {
        error_code(d, application ? "application_error" : "connection_error", *code, application);
    }
    event("connection_closed", d.json());
    write_ = {};
}
} // namespace pace::quic::detail
