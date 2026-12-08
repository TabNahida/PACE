#include "http2/native.hpp"

#include "http/multiplex_fields.hpp"
#include "http/priority.hpp"
#include "http2/hpack.hpp"
#include "net/socket_address.hpp"

#include <array>
#include <charconv>
#include <limits>
#include <map>
#include <set>

namespace pace::http2::wire
{
namespace
{
using clock = std::chrono::steady_clock;
constexpr std::int64_t max_window = stream_id_mask;
constexpr std::uint32_t max_frame_size = 0xff'ffff;

struct rate
{
    clock::time_point since{};
    std::size_t count = 0;

    bool accept(clock::time_point now, std::chrono::milliseconds window, std::size_t maximum)
    {
        if (now - since >= window)
        {
            since = now;
            count = 0;
        }
        if (count == maximum)
        {
            return false;
        }
        ++count;
        return true;
    }
};

using http::parse_priority;
using http::priority_parameters;

struct field_section
{
    frame first;
    std::string block;
    std::size_t count = 0;
    std::uint32_t stream_error = no_error;
    bool discard = false;
};

bool has_flag(const frame_header& head, std::uint8_t flag)
{
    return (head.flags & flag) != 0;
}

using namespace http::multiplex_fields;

} // namespace

struct session
{
    bool server;
    limits bounds;
    void* context;
    frame_callback begin_headers, received_frame;
    header_callback received_header;
    indexed_callback received_indexed;
    data_callback received_data;
    close_callback closed;
    hpack encoder;
    hpack decoder;
    stream_table streams;
    std::map<std::int32_t, priority_parameters> idle_priorities;
    std::set<std::int32_t> resets_sent;
    std::deque<std::int32_t> reset_order;
    std::deque<std::int32_t> local_requests;
    std::vector<std::pair<std::int32_t, std::uint32_t>> local_resets;
    std::vector<std::int32_t> local_ends;
    std::array<std::int32_t, 8> last_incremental{};
    receive_credit receive_window;
    std::int64_t send_window = initial_window;
    std::int64_t peer_initial_window = initial_window;
    std::uint32_t peer_max_frame = default_frame_size;
    std::uint32_t peer_concurrency = stream_id_mask;
    std::uint32_t next_stream = 1;
    std::int32_t last_peer_stream = 0, last_local_stream = 0, last_processed_stream = 0;
    std::uint32_t peer_last_stream = stream_id_mask;
    std::size_t active_local = 0, accepted = 0;
    std::size_t preface_bytes = 0, queued_control_frames = 0;
    static constexpr std::uint64_t service_interval = std::uint64_t{64} * 1024;
    std::uint64_t data_bytes = 0, last_fair_service = 0;
    // Set by choose_data: a stream has body data ready and no flow-control credit to send it.
    bool credit_starved = false;
    std::uint32_t initial_receive_window = initial_window;
    std::uint32_t advertised_receive_window = initial_window;
    bool output_overflow = false;
    std::uint32_t error = no_error;
    bool peer_goaway = false, local_goaway = false, failed = false, first_frame = true;
    bool peer_connect = false, prioritized = false;
    std::optional<bool> peer_no_priorities;
    rate reset_rate, settings_rate, ping_rate, empty_rate;
    clock::time_point now = clock::now();
    std::optional<clock::time_point> settings_sent;
    std::optional<field_section> section;

    // Only an initial request decoded without mutating HPACK can be replayed. Any full decode or
    // change of decoder limits invalidates these borrowed table entries before they can be used again.
    struct previous_head
    {
        hpack_field_block fields;
        std::string block;
        std::optional<std::uint64_t> content_length;
        priority_parameters priority;
        bool end_stream = false, head_request = false, connect_request = false;
    } previous;

    std::string queued, input;
    std::size_t gathered_bytes = 0;
    std::array<std::uint8_t, default_frame_size> body_buffer{};

    session(
        bool is_server,
        const limits& value,
        void* user,
        frame_callback begin,
        header_callback header,
        data_callback chunk,
        frame_callback received,
        close_callback close,
        indexed_callback indexed
    )
        : server(is_server)
        , bounds(value)
        , context(user)
        , begin_headers(begin)
        , received_frame(received)
        , received_header(header)
        , received_indexed(indexed)
        , received_data(chunk)
        , closed(close)
        , preface_bytes(is_server ? 0 : client_preface.size())
        , queued(is_server ? std::string{} : std::string(client_preface))
    {
        encoder.encoder_limit(std::min<std::size_t>(4096, bounds.max_dynamic_table_bytes));
    }

    bool notify(int result)
    {
        if (result != 0)
        {
            fail(internal_error);
            return false;
        }
        return true;
    }

    void send_goaway(std::uint32_t code)
    {
        std::string body;
        append_uint(body, static_cast<std::uint32_t>(last_processed_stream), 4);
        append_uint(body, code, 4);
        if (failed)
        {
            write_frame(queued, goaway, flag_none, 0, body);
        }
        else
        {
            send_frame(goaway, flag_none, 0, body);
        }
        local_goaway = true;
    }

    void fail(std::uint32_t code)
    {
        if (!failed)
        {
            error = code;
            failed = true;
            queued.clear();
            gathered_bytes = 0;
            send_goaway(code);
        }
    }

    void send_frame(
        std::uint8_t type,
        std::uint8_t flags,
        std::int32_t id,
        std::string_view bytes,
        bool startup = false
    )
    {
        if (failed)
        {
            return;
        }
        const bool control = !startup
                             && (type == rst_stream || type == window_update
                                 || ((type == ping || type == settings) && (flags & flag_ack) != 0));
        if ((control && queued_control_frames >= bounds.max_queued_control_frames)
            || frame_header_size + bytes.size() > bounds.max_queued_output_bytes - queued.size() - gathered_bytes)
        {
            output_overflow = true;
            fail(enhance_your_calm);
            return;
        }
        queued_control_frames += control;
        write_frame(queued, type, flags, id, bytes);
    }

    void credit(receive_credit& window, std::int32_t id, std::size_t count)
    {
        if (const auto increment = window.credit(count))
        {
            std::string update;
            append_uint(update, increment, 4);
            send_frame(window_update, flag_none, id, update);
        }
    }

    bool idle(std::int32_t id) const
    {
        return id % 2 == 0 || id > (server ? last_peer_stream : last_local_stream);
    }

    void retire(std::int32_t id, std::uint32_t code)
    {
        auto it = streams.find(id);
        if (it != streams.end())
        {
            if (!server && id <= last_local_stream)
            {
                --active_local;
            }
            notify(closed(this, id, it->second, code, context));
            streams.erase(it);
        }
    }

    void maybe_retire(std::int32_t id, const stream& state)
    {
        if (state.local_closed && state.remote_closed)
        {
            retire(id, no_error);
        }
    }

    void reset(std::int32_t id, std::uint32_t code, bool peer_error = true)
    {
        if (failed || (peer_error && !allow(reset_rate, bounds.max_resets_per_window)))
        {
            return;
        }
        std::string body;
        append_uint(body, code, 4);
        send_frame(rst_stream, flag_none, id, body);
        if (resets_sent.insert(id).second)
        {
            reset_order.push_back(id);
            if (reset_order.size() > bounds.max_concurrent_streams + bounds.max_resets_per_window)
            {
                resets_sent.erase(reset_order.front());
                reset_order.pop_front();
            }
        }
        retire(id, code);
    }

    bool allow(rate& counter, std::size_t maximum)
    {
        if (!counter.accept(now, bounds.abuse_window, maximum))
        {
            fail(enhance_your_calm);
            return false;
        }
        return true;
    }

    void send_header_block(std::int32_t id, std::string_view block, std::uint8_t flags)
    {
        bool initial = true;
        do
        {
            const auto count = std::min<std::size_t>(block.size(), peer_max_frame);
            auto frame_flags = initial ? flags : flag_none;
            if (count == block.size())
            {
                frame_flags |= flag_end_headers;
            }
            send_frame(initial ? headers : continuation, frame_flags, id, block.substr(0, count));
            block.remove_prefix(count);
            initial = false;
        } while (!block.empty());
    }

    void send_headers(std::int32_t id, const http::header_map& fields, std::uint8_t flags)
    {
        send_header_block(id, encoder.encode(fields), flags);
    }

    bool validate_fields(const auto& fields, stream& state, bool end_stream)
    {
        bool regular = false;
        std::string_view method;
        std::string_view scheme;
        std::string_view path;
        std::string_view authority;
        std::string_view host;
        std::string_view protocol;
        std::string_view status;
        std::uint32_t pseudo = 0;
        std::optional<std::uint64_t> length;
        std::optional<priority_parameters> requested_priority;
        for (const auto& field : fields)
        {
            const auto& name = field.name;
            const auto& value = field.value;
            if (!valid_field_value(value))
            {
                return false;
            }
            if (name.starts_with(':'))
            {
                if (regular || state.received_head)
                {
                    return false;
                }
                const std::array<std::string_view, 6>
                    names{":method", ":scheme", ":path", ":authority", ":protocol", ":status"};
                const std::array<std::string_view*, 6> values{&method, &scheme, &path, &authority, &protocol, &status};
                const auto index =
                    static_cast<std::size_t>(std::find(names.begin(), names.end(), name) - names.begin());
                if (index == names.size() || (pseudo & (1U << index)) != 0)
                {
                    return false;
                }
                pseudo |= 1U << index;
                *values[index] = value;
                continue;
            }
            regular = true;
            if (!valid_regular_field(name, value) || (name == "te" && (!server || state.received_head)))
            {
                return false;
            }
            if (name == "host")
            {
                if (state.received_head || !host.empty() || !valid_authority(value))
                {
                    return false;
                }
                host = value;
            }
            else if (name == "content-length")
            {
                std::uint64_t bytes = 0;
                const auto result = std::from_chars(value.data(), value.data() + value.size(), bytes);
                if (state.received_head || result.ec != std::errc{} || result.ptr != value.data() + value.size()
                    || (length && *length != bytes))
                {
                    return false;
                }
                length = bytes;
            }
            else if (name == "priority")
            {
                requested_priority = parse_priority(value);
            }
        }
        if (state.received_head)
        {
            return end_stream && (!state.content_length || state.received_bytes == *state.content_length);
        }
        if (server)
        {
            constexpr unsigned status_bit = 1U << 5;
            constexpr unsigned protocol_bit = 1U << 4;
            if ((pseudo & status_bit) != 0 || !valid_token(method)
                || ((pseudo & (1U << 3)) != 0 && !valid_authority(authority))
                || (!authority.empty() && !host.empty() && !ascii::iequals(authority, host)))
            {
                return false;
            }
            if (method == "CONNECT" && (pseudo & protocol_bit) == 0)
            {
                if (authority.empty() || (pseudo & ((1U << 1) | (1U << 2))) != 0)
                {
                    return false;
                }
            }
            else if (
                !valid_scheme(scheme) || (authority.empty() && host.empty()) || !valid_path(path, method)
                || ((pseudo & protocol_bit) != 0
                    && (method != "CONNECT" || !valid_token(protocol) || authority.empty()))
            )
            {
                return false;
            }
            state.received_head = true;
            state.head_request = method == "HEAD";
            state.connect_request = method == "CONNECT";
            if (requested_priority && !state.priority_overridden)
            {
                state.priority = *requested_priority;
                prioritized = true;
            }
        }
        else
        {
            unsigned code = 0;
            if (pseudo != (1U << 5) || status.size() != 3)
            {
                return false;
            }
            const auto parsed = std::from_chars(status.data(), status.data() + status.size(), code);
            if (parsed.ec != std::errc{} || parsed.ptr != status.data() + status.size() || code < 100 || code > 599
                || code == 101 || (code < 200 && end_stream))
            {
                return false;
            }
            state.received_head = code >= 200;
            const bool tunnel = state.connect_request && code >= 200 && code < 300;
            state.no_response_body =
                !tunnel && (state.head_request || code < 200 || code == 204 || code == 205 || code == 304);
            if (state.no_response_body || tunnel)
            {
                length.reset();
            }
        }
        state.content_length = length;
        return !end_stream || !length || *length == 0;
    }

    void deliver_validated(field_section& pending, stream& state, auto& fields, std::size_t list_size, auto deliver)
    {
        const auto id = pending.first.hd.stream_id;
        const bool ended = has_flag(pending.first.hd, flag_end_stream);
        if (pending.first.headers.cat == hcat_request)
        {
            last_processed_stream = id;
        }
        pending.first.application = &state;
        if (!notify(begin_headers(this, &pending.first, context)))
        {
            return;
        }
        if (!notify(deliver(this, &pending.first, fields, list_size, context)))
        {
            return;
        }
        if (notify(received_frame(this, &pending.first, context)) && ended)
        {
            state.remote_closed = true;
            maybe_retire(id, state);
        }
    }

    void finish_headers(field_section& pending, std::string_view block)
    {
        if (received_indexed && !pending.discard && pending.stream_error == no_error)
        {
            auto& state = streams.at(pending.first.hd.stream_id);
            const bool ended = has_flag(pending.first.hd, flag_end_stream);
            const bool request = pending.first.headers.cat == hcat_request;
            auto& views = previous.fields;
            if (request && !previous.block.empty() && ended == previous.end_stream && previous.block == block)
            {
                state.received_head = true;
                state.head_request = previous.head_request;
                state.connect_request = previous.connect_request;
                state.content_length = previous.content_length;
                if (!state.priority_overridden)
                {
                    state.priority = previous.priority;
                }
                auto fields = std::span(views.entries).first(views.count);
                deliver_validated(pending, state, fields, views.list_size, received_indexed);
                return;
            }
            previous.block.clear();
            if (decoder.decode_views(
                    block,
                    bounds.max_header_bytes,
                    bounds.max_decoded_header_bytes,
                    bounds.max_header_fields,
                    views
                ))
            {
                auto fields = std::span(views.entries).first(views.count);
                if (!validate_fields(fields, state, ended))
                {
                    reset(pending.first.hd.stream_id, protocol_error);
                    return;
                }
                if (request && !state.priority_overridden)
                {
                    previous.block.assign(block);
                    previous.end_stream = ended;
                    previous.head_request = state.head_request;
                    previous.connect_request = state.connect_request;
                    previous.content_length = state.content_length;
                    previous.priority = state.priority;
                }
                deliver_validated(pending, state, fields, views.list_size, received_indexed);
                return;
            }
        }
        previous.block.clear();
        auto decoded = decoder.decode(
            block,
            bounds.max_header_bytes,
            bounds.max_decoded_header_bytes,
            bounds.max_header_fields,
            !pending.discard && pending.stream_error == no_error
        );
        if (decoded.error != hpack_error::none)
        {
            fail(decoded.error == hpack_error::header_limit ? enhance_your_calm : compression_error);
            return;
        }
        const auto id = pending.first.hd.stream_id;
        if (pending.stream_error != no_error)
        {
            reset(id, pending.stream_error);
            if (!failed && !local_goaway && accepted == bounds.max_requests_per_connection)
            {
                send_goaway(no_error);
            }
            return;
        }
        if (pending.discard)
        {
            return;
        }
        auto& state = streams.at(id);
        if (!validate_fields(decoded.fields, state, has_flag(pending.first.hd, flag_end_stream)))
        {
            reset(id, protocol_error);
            return;
        }
        deliver_validated(pending, state, decoded.fields, decoded.list_size, received_header);
    }

    void append_headers(field_section& pending, const frame_header& head, std::string_view payload)
    {
        if (++pending.count > bounds.max_header_block_frames
            || payload.size() > bounds.max_header_block_bytes - pending.block.size())
        {
            fail(enhance_your_calm);
            return;
        }
        if (pending.count == 1 && has_flag(head, flag_end_headers))
        {
            finish_headers(pending, payload);
            section.reset();
            return;
        }
        pending.block.append(payload);
        if (has_flag(head, flag_end_headers))
        {
            finish_headers(pending, pending.block);
            section.reset();
        }
    }

    bool unpad(const frame_header& head, std::string_view& payload)
    {
        if (!has_flag(head, flag_padded))
        {
            return true;
        }
        if (payload.empty())
        {
            fail(protocol_error);
            return false;
        }
        const auto padding = static_cast<unsigned char>(payload.front());
        if (padding >= payload.size())
        {
            fail(protocol_error);
            return false;
        }
        payload.remove_prefix(1);
        payload.remove_suffix(padding);
        return true;
    }

    void read_headers(const frame_header& head, std::string_view payload)
    {
        if (!unpad(head, payload))
        {
            return;
        }
        const auto id = head.stream_id;
        auto& pending = section.emplace();
        pending.first.hd = head;
        if (has_flag(head, flag_priority))
        {
            if (payload.size() < 5)
            {
                fail(frame_size_error);
                return;
            }
            if ((read_uint(payload.substr(0, 4)) & stream_id_mask) == static_cast<std::uint32_t>(id))
            {
                pending.stream_error = protocol_error;
            }
            payload.remove_prefix(5);
        }
        auto it = streams.find(id);
        if (id % 2 == 0 || (!server && idle(id)))
        {
            fail(protocol_error);
            return;
        }
        if (it != streams.end() && it->second.remote_closed)
        {
            pending.stream_error = stream_closed;
        }
        else if (it == streams.end() && !idle(id))
        {
            if (!resets_sent.contains(id))
            {
                fail(stream_closed);
                return;
            }
            pending.discard = true;
        }
        else if (it == streams.end())
        {
            last_peer_stream = id;
            pending.first.headers.cat = hcat_request;
            auto saved = idle_priorities.extract(id);
            idle_priorities.erase(idle_priorities.begin(), idle_priorities.upper_bound(id));
            if (local_goaway || peer_goaway || streams.size() + idle_priorities.size() >= bounds.max_concurrent_streams
                || accepted == bounds.max_requests_per_connection)
            {
                pending.stream_error = refused_stream;
            }
            else
            {
                ++accepted;
                auto& state = streams[id];
                state.send_window = peer_initial_window;
                state.receive_window.available = initial_receive_window;
                if (saved)
                {
                    state.priority = saved.mapped();
                    state.priority_overridden = true;
                }
            }
        }
        append_headers(pending, head, payload);
    }

    void read_data(const frame_header& head, std::string_view payload)
    {
        const auto id = head.stream_id;
        if (idle(id))
        {
            fail(protocol_error);
            return;
        }
        if (!unpad(head, payload))
        {
            return;
        }
        if (payload.empty() && !has_flag(head, flag_end_stream)
            && !allow(empty_rate, bounds.max_empty_frames_per_window))
        {
            return;
        }
        if (!receive_window.debit(head.length))
        {
            fail(flow_control_error);
            return;
        }
        auto it = streams.find(id);
        if (it == streams.end() || it->second.remote_closed)
        {
            credit(receive_window, 0, head.length);
            if (it != streams.end())
            {
                reset(id, stream_closed);
            }
            else if (!resets_sent.contains(id))
            {
                fail(stream_closed);
            }
            return;
        }
        auto& state = it->second;
        if (!state.receive_window.debit(head.length))
        {
            credit(receive_window, 0, head.length);
            reset(id, flow_control_error);
            return;
        }
        const bool ended = has_flag(head, flag_end_stream);
        state.received_bytes += payload.size();
        if (!state.received_head || (state.no_response_body && !payload.empty())
            || (state.content_length
                && (state.received_bytes > *state.content_length
                    || (ended && state.received_bytes != *state.content_length))))
        {
            credit(receive_window, 0, head.length);
            reset(id, protocol_error);
            return;
        }
        const auto padding = head.length - payload.size();
        credit(receive_window, 0, padding);
        credit(state.receive_window, id, padding);
        if (!payload.empty()
            && !notify(received_data(
                this,
                head.flags,
                id,
                reinterpret_cast<const std::uint8_t*>(payload.data()),
                payload.size(),
                context
            )))
        {
            return;
        }
        const frame incoming{.hd = head, .application = &state};
        if (notify(received_frame(this, &incoming, context)) && ended)
        {
            state.remote_closed = true;
            maybe_retire(id, state);
        }
    }

    void read_settings(const frame_header& head, std::string_view payload)
    {
        if (!allow(settings_rate, bounds.max_settings_per_window))
        {
            return;
        }
        if (has_flag(head, flag_ack))
        {
            if (!settings_sent)
            {
                fail(protocol_error);
                return;
            }
            settings_sent.reset();
            previous.block.clear();
            decoder.decoder_limit(bounds.max_dynamic_table_bytes);
            const auto delta = static_cast<std::int64_t>(advertised_receive_window) - initial_receive_window;
            for (auto& [id, item] : streams)
            {
                (void)id;
                item.receive_window.available += delta;
            }
            initial_receive_window = advertised_receive_window;
            const frame incoming{.hd = head};
            notify(received_frame(this, &incoming, context));
            return;
        }
        for (std::size_t i = 0; i < payload.size(); i += 6)
        {
            const auto name = read_uint(payload.substr(i, 2));
            const auto value = read_uint(payload.substr(i + 2, 4));
            switch (name)
            {
                case settings_header_table_size:
                    encoder.encoder_limit(std::min<std::size_t>(value, bounds.max_dynamic_table_bytes));
                    break;
                case settings_enable_push:
                    if (value > 1 || (!server && value != 0))
                    {
                        fail(protocol_error);
                    }
                    break;
                case settings_max_concurrent_streams:
                    peer_concurrency = value;
                    break;
                case settings_initial_window_size:
                {
                    if (value > max_window)
                    {
                        fail(flow_control_error);
                        break;
                    }
                    const auto change = value - peer_initial_window;
                    for (auto& [id, item] : streams)
                    {
                        (void)id;
                        item.send_window += change;
                        if (item.send_window > max_window)
                        {
                            fail(flow_control_error);
                            break;
                        }
                    }
                    peer_initial_window = value;
                    break;
                }
                case settings_max_frame_size:
                    if (value < default_frame_size || value > max_frame_size)
                    {
                        fail(protocol_error);
                    }
                    else
                    {
                        peer_max_frame = value;
                    }
                    break;
                case settings_enable_connect_protocol:
                    if (value > 1 || (peer_connect && value == 0))
                    {
                        fail(protocol_error);
                    }
                    else if (!server)
                    {
                        peer_connect = value == 1;
                    }
                    break;
                case settings_no_rfc7540_priorities:
                    if (value > 1 || (peer_no_priorities && *peer_no_priorities != (value != 0)))
                    {
                        fail(protocol_error);
                    }
                    else
                    {
                        peer_no_priorities = value != 0;
                    }
                    break;
                default:
                    break;
            }
            if (failed)
            {
                return;
            }
        }
        send_frame(settings, flag_ack, 0, {});
        const frame incoming{.hd = head};
        notify(received_frame(this, &incoming, context));
    }

    void read_window(std::int32_t id, std::string_view payload)
    {
        const auto increment = read_uint(payload) & stream_id_mask;
        if (id == 0)
        {
            send_window += increment;
            if (increment == 0 || send_window > max_window)
            {
                fail(increment == 0 ? protocol_error : flow_control_error);
            }
            return;
        }
        if (idle(id))
        {
            fail(protocol_error);
            return;
        }
        if (auto it = streams.find(id); it != streams.end())
        {
            it->second.send_window += increment;
            if (increment == 0 || it->second.send_window > max_window)
            {
                reset(id, increment == 0 ? protocol_error : flow_control_error);
            }
        }
    }

    void read_goaway(const frame_header& head, std::string_view payload)
    {
        const auto id = read_uint(payload.substr(0, 4)) & stream_id_mask;
        if (id > peer_last_stream)
        {
            fail(protocol_error);
            return;
        }
        peer_last_stream = id;
        peer_goaway = true;
        frame incoming{.hd = head};
        incoming.goaway.error_code = read_uint(payload.substr(4, 4));
        if (!notify(received_frame(this, &incoming, context)))
        {
            return;
        }
        if (incoming.goaway.error_code != no_error)
        {
            failed = true;
            error = incoming.goaway.error_code;
        }
        if (!server)
        {
            local_requests.clear();
            for (auto it = streams.begin(); it != streams.end();)
            {
                const auto current = it++;
                if (!current->second.pending_head.empty() || std::cmp_greater(current->first, id))
                {
                    retire(current->first, refused_stream);
                }
            }
        }
    }

    void read_priority_update(std::string_view payload)
    {
        const auto id = static_cast<std::int32_t>(read_uint(payload.substr(0, 4)) & stream_id_mask);
        if (id == 0 || id % 2 == 0)
        {
            fail(protocol_error);
            return;
        }
        const auto value = parse_priority(payload.substr(4));
        prioritized = true;
        if (auto it = streams.find(id); it != streams.end())
        {
            it->second.priority = value;
            it->second.priority_overridden = true;
        }
        else if (idle(id))
        {
            if (!idle_priorities.contains(id)
                && idle_priorities.size() + streams.size() >= bounds.max_concurrent_streams)
            {
                fail(protocol_error);
                return;
            }
            idle_priorities.insert_or_assign(id, value);
        }
    }

    bool validate_frame(const frame_header& head)
    {
        if (head.length > default_frame_size)
        {
            fail(frame_size_error);
            return false;
        }
        if (first_frame && (head.type != settings || has_flag(head, flag_ack)))
        {
            fail(protocol_error);
            return false;
        }
        if (section ? (head.type != continuation || head.stream_id != section->first.hd.stream_id)
                    : head.type == continuation)
        {
            fail(protocol_error);
            return false;
        }
        const auto id = head.stream_id;
        const auto length = head.length;
        switch (head.type)
        {
            case settings:
                if (id != 0 || length % 6 != 0 || (has_flag(head, flag_ack) && length != 0))
                {
                    fail(id != 0 ? protocol_error : frame_size_error);
                }
                break;
            case ping:
            case goaway:
            case priority_update:
                if (id != 0 || (head.type == priority_update && !server))
                {
                    fail(protocol_error);
                }
                else if (head.type == ping ? length != 8 : length < (head.type == goaway ? 8U : 4U))
                {
                    fail(frame_size_error);
                }
                break;
            case data:
            case headers:
            case priority:
            case rst_stream:
                if (id == 0)
                {
                    fail(protocol_error);
                }
                else if (head.type == rst_stream && length != 4)
                {
                    fail(frame_size_error);
                }
                else if (head.type == priority && length != 5)
                {
                    if (idle(id))
                    {
                        fail(frame_size_error);
                    }
                }
                break;
            case push_promise:
                fail(protocol_error);
                break;
            case window_update:
                if (length != 4)
                {
                    fail(frame_size_error);
                }
                break;
            default:
                break;
        }
        return !failed;
    }

    void read_frame(const frame_header& head, std::string_view payload)
    {
        first_frame = false;
        const auto id = head.stream_id;
        switch (head.type)
        {
            case data:
                read_data(head, payload);
                break;
            case headers:
                read_headers(head, payload);
                break;
            case continuation:
                if (section)
                {
                    append_headers(*section, head, payload);
                }
                break;
            case settings:
                read_settings(head, payload);
                break;
            case ping:
                if (allow(ping_rate, bounds.max_pings_per_window) && !has_flag(head, flag_ack))
                {
                    send_frame(ping, flag_ack, 0, payload);
                }
                break;
            case priority:
                if (payload.size() != 5
                    || (read_uint(payload.substr(0, 4)) & stream_id_mask) == static_cast<std::uint32_t>(id))
                {
                    if (idle(id))
                    {
                        fail(protocol_error);
                    }
                    else
                    {
                        reset(id, payload.size() == 5 ? protocol_error : frame_size_error);
                    }
                }
                break;
            case priority_update:
                read_priority_update(payload);
                break;
            case window_update:
                read_window(id, payload);
                break;
            case rst_stream:
                if (idle(id))
                {
                    fail(protocol_error);
                }
                else if (allow(reset_rate, bounds.max_resets_per_window))
                {
                    const frame reset_frame{.hd = head, .headers = {}, .goaway = {}};
                    if (notify(received_frame(this, &reset_frame, context)))
                    {
                        retire(id, read_uint(payload));
                    }
                }
                break;
            case goaway:
                read_goaway(head, payload);
                break;
            default:
                if (payload.empty())
                {
                    allow(empty_rate, bounds.max_empty_frames_per_window);
                }
                break;
        }
    }

    std::size_t parse(std::string_view bytes)
    {
        std::size_t consumed = 0;
        while (!failed)
        {
            const auto head = read_frame_header(bytes);
            if (!head || !validate_frame(*head))
            {
                break;
            }
            const auto size = frame_header_size + head->length;
            if (bytes.size() < size)
            {
                break;
            }
            read_frame(*head, bytes.substr(frame_header_size, head->length));
            bytes.remove_prefix(size);
            consumed += size;
        }
        return consumed;
    }

    bool writable(const stream& state) const
    {
        return (state.body.read_callback || !state.body.buffered.empty()) && !state.deferred
               && (state.data_finished || (send_window > 0 && state.send_window > 0));
    }

    auto choose_data()
    {
        const bool give_turn = data_bytes - last_fair_service >= service_interval;
        auto waiting = streams.end();
        auto chosen = streams.end();
        for (auto it = streams.begin(); it != streams.end(); ++it)
        {
            const auto& item = it->second;
            if (!item.pending_head.empty() || !writable(item))
            {
                credit_starved = credit_starved
                                 || (item.pending_head.empty() && !item.deferred
                                     && (item.body.read_callback || !item.body.buffered.empty()));
                continue;
            }
            if (give_turn && (waiting == streams.end() || item.last_service < waiting->second.last_service))
            {
                waiting = it;
            }
            if (!prioritized && !give_turn)
            {
                return it;
            }
            if (chosen == streams.end() || item.priority.urgency < chosen->second.priority.urgency)
            {
                chosen = it;
                continue;
            }
            const auto& current = chosen->second.priority;
            if (item.priority.urgency == current.urgency && current.incremental
                && (!item.priority.incremental
                    || (chosen->first <= last_incremental[current.urgency]
                        && it->first > last_incremental[current.urgency])))
            {
                chosen = it;
            }
        }
        return waiting == streams.end() ? chosen : waiting;
    }

    static constexpr std::size_t batch_size = std::size_t{64} * 1024;

    bool gather_data(output_batch& batch, stream& item, std::uint8_t flags, std::int32_t id, std::string_view payload)
    {
        const auto& owner = item.split_body ? *item.split_body : item.outgoing;
        if (owner.empty() || payload.empty())
        {
            return false;
        }
        // Only stream-owned bytes can outlive the DATA provider. The remaining view is always a suffix.
        const auto remaining = item.body.buffered.size();
        if (remaining > owner.size() || payload.size() > owner.size() - remaining)
        {
            return false;
        }
        const auto begin = owner.size() - remaining - payload.size();
        const auto available = bounds.max_queued_output_bytes - queued.size() - gathered_bytes;
        const auto retention_limit = std::min(batch_size, bounds.max_queued_output_bytes);
        if (owner.data() + begin != payload.data() || frame_header_size + payload.size() > available
            || owner.capacity() > retention_limit - batch.retained_capacity)
        {
            return false;
        }
        batch.retained_capacity += owner.capacity();
        write_frame_header(queued, data, flags, id, payload.size());
        gathered_bytes += payload.size();
        auto& part = batch.bodies.emplace_back();
        part.header_end = queued.size();
        part.wire_end = queued.size() + gathered_bytes;
        if (!item.split_body && payload.size() == owner.size())
        {
            part.payload = std::move(item.outgoing);
        }
        else
        {
            if (!item.split_body)
            {
                item.split_body =
                    std::allocate_shared<std::string>(reactor_allocator<std::string>{}, std::move(item.outgoing));
                item.body.buffered = std::string_view(*item.split_body).substr(begin + payload.size());
            }
            part.owner = item.split_body;
            part.begin = begin;
            part.length = payload.size();
        }
        return true;
    }

    void produce_data(std::int32_t id, stream& item, output_batch* batch)
    {
        const auto capacity = static_cast<std::size_t>(std::max<std::int64_t>(
            0,
            std::min({send_window, item.send_window, static_cast<std::int64_t>(body_buffer.size())})
        ));
        if (data_bytes - last_fair_service >= service_interval)
        {
            last_fair_service = data_bytes;
        }
        std::uint32_t flags = 0;
        const bool buffered = !item.body.buffered.empty();
        std::string_view payload;
        if (buffered)
        {
            payload = item.body.buffered.substr(0, capacity);
            item.body.buffered.remove_prefix(payload.size());
            if (item.body.buffered.empty())
            {
                flags = data_flag_eof;
                if (!item.pending_trailers.empty())
                {
                    flags |= data_flag_no_end_stream;
                }
            }
        }
        else
        {
            const auto count =
                item.body.read_callback(this, id, body_buffer.data(), capacity, &flags, &item.body.source, context);
            if (count == err_deferred)
            {
                item.deferred = true;
                return;
            }
            if (count < 0 || std::cmp_greater(count, capacity))
            {
                fail(internal_error);
                return;
            }
            payload = {reinterpret_cast<const char*>(body_buffer.data()), static_cast<std::size_t>(count)};
        }
        const auto count = static_cast<std::int64_t>(payload.size());
        const bool eof = (flags & data_flag_eof) != 0;
        const bool end = eof && (flags & data_flag_no_end_stream) == 0;
        if (count != 0 || end)
        {
            const auto flags_out = end ? flag_end_stream : flag_none;
            if (!batch || !buffered || !gather_data(*batch, item, flags_out, id, payload))
            {
                send_frame(data, flags_out, id, payload);
            }
        }
        send_window -= count;
        item.send_window -= count;
        data_bytes += static_cast<std::uint64_t>(count);
        item.last_service = data_bytes;
        last_incremental[item.priority.urgency] = id;
        if (eof)
        {
            item.body = {};
            item.split_body.reset();
            if (!end)
            {
                send_headers(id, item.pending_trailers, flag_end_stream);
            }
            item.local_closed = true;
            maybe_retire(id, item);
        }
        else if (count == 0)
        {
            item.deferred = true;
        }
    }

    void produce(output_batch* batch)
    {
        credit_starved = false;
        while (!failed && !peer_goaway && queued.size() + gathered_bytes < batch_size && !local_requests.empty()
               && active_local < peer_concurrency)
        {
            const auto id = local_requests.front();
            local_requests.pop_front();
            auto it = streams.find(id);
            if (it == streams.end())
            {
                continue;
            }
            last_local_stream = id;
            ++active_local;
            auto& item = it->second;
            send_headers(id, item.pending_head, item.body.read_callback ? flag_none : flag_end_stream);
            item.pending_head.clear();
            item.local_closed = item.body.read_callback == nullptr;
        }
        while (!failed && queued.size() + gathered_bytes < batch_size)
        {
            const auto it = choose_data();
            if (it == streams.end())
            {
                break;
            }
            produce_data(it->first, it->second, batch);
        }
    }
};

session* create(
    bool server,
    const limits& bounds,
    void* context,
    frame_callback begin,
    header_callback header,
    data_callback chunk,
    frame_callback received,
    close_callback closed,
    indexed_callback indexed
)
{
    return new session(server, bounds, context, begin, header, chunk, received, closed, indexed);
}

stream_table& open_streams(session* state)
{
    return state->streams;
}

void del(session* state)
{
    delete state;
}

const char* strerror(int)
{
    return "protocol engine callback failed";
}

std::uint32_t get_next_stream_id(const session* state)
{
    return state->next_stream;
}

std::int32_t get_remote_window_size(const session* state)
{
    return static_cast<std::int32_t>(state->send_window);
}

std::int32_t get_stream_remote_window_size(const session* state, std::int32_t id)
{
    const auto it = state->streams.find(id);
    return it == state->streams.end() ? 0 : static_cast<std::int32_t>(it->second.send_window);
}

bool can_submit(const session* state)
{
    return !state->failed && !state->local_goaway && !state->peer_goaway && state->next_stream <= stream_id_mask;
}

std::uint32_t peer_concurrency_limit(const session* state)
{
    return state->peer_concurrency;
}

bool extended_connect(const session* state)
{
    return state->peer_connect;
}

std::uint32_t connection_error(const session* state)
{
    return state->error;
}

bool want_read(const session* state)
{
    return !state->failed && (!state->peer_goaway || !state->streams.empty());
}

bool want_write(session* state)
{
    if (!state->queued.empty() || !state->local_resets.empty() || !state->local_ends.empty())
    {
        return true;
    }
    return !state->failed
           && ((!state->local_requests.empty() && state->active_local < state->peer_concurrency)
               || state->choose_data() != state->streams.end());
}

std::ptrdiff_t mem_recv(session* state, const std::uint8_t* input, std::size_t size)
{
    std::string_view bytes(reinterpret_cast<const char*>(input), size);
    if (state->failed)
    {
        return static_cast<std::ptrdiff_t>(size);
    }
    state->now = clock::now();
    if (state->preface_bytes < client_preface.size())
    {
        const auto count = std::min(bytes.size(), client_preface.size() - state->preface_bytes);
        if (bytes.substr(0, count) != client_preface.substr(state->preface_bytes, count))
        {
            state->fail(protocol_error);
            return static_cast<std::ptrdiff_t>(size);
        }
        state->preface_bytes += count;
        bytes.remove_prefix(count);
    }
    if (!state->input.empty())
    {
        // TCP passes at most one maximum-sized frame per read. Preserve only an incomplete suffix.
        state->input.append(bytes);
        const auto consumed = state->parse(state->input);
        state->input.erase(0, consumed);
    }
    else
    {
        bytes.remove_prefix(state->parse(bytes));
        state->input.assign(bytes);
    }
    if (state->failed)
    {
        state->input.clear();
    }
    return static_cast<std::ptrdiff_t>(size);
}

static void take_output(session* state, std::string& output, output_batch* batch)
{
    for (const auto& [id, code] : std::exchange(state->local_resets, {}))
    {
        if (state->failed)
        {
            break;
        }
        if (!state->idle(id))
        {
            state->reset(id, code, code != cancel && code != internal_error && code != connect_error);
        }
        else
        {
            state->retire(id, code);
        }
    }
    for (const auto id : std::exchange(state->local_ends, {}))
    {
        state->retire(id, no_error);
    }
    state->produce(batch);
    if (batch)
    {
        batch->payload_bytes = std::exchange(state->gathered_bytes, 0);
        if (state->failed)
        {
            batch->bodies.clear();
        }
    }
    output.clear();
    state->queued.swap(output);
    state->queued_control_frames = 0;
}

void take_output(session* state, std::string& output)
{
    take_output(state, output, nullptr);
}

void take_output(session* state, output_batch& output)
{
    output.bodies.clear();
    output.retained_capacity = 0;
    take_output(state, output.bytes, &output);
}

std::size_t output_batch::buffers(std::size_t offset, std::span<std::string_view> parts) const
{
    std::size_t count = 0;
    const auto append = [&](std::string_view part)
    {
        if (offset >= part.size())
        {
            offset -= part.size();
        }
        else if (count < parts.size())
        {
            parts[count++] = part.substr(std::exchange(offset, 0));
        }
    };
    const std::string_view headers(bytes);
    std::size_t pos = 0;
    auto it = bodies.begin();
    if (offset && !bodies.empty())
    {
        it = std::upper_bound(
            bodies.begin(),
            bodies.end(),
            offset,
            [](std::size_t n, const body& piece) { return n < piece.wire_end; }
        );
        if (it != bodies.begin())
        {
            const auto& last = *std::prev(it);
            pos = last.header_end;
            offset -= last.wire_end;
        }
    }
    for (; it != bodies.end(); ++it)
    {
        const auto& body = *it;
        append(headers.substr(pos, body.header_end - pos));
        append(body.bytes());
        pos = body.header_end;
        if (count == parts.size())
        {
            break;
        }
    }
    append(headers.substr(pos));
    return count;
}

void check_timeout(session* state, std::chrono::steady_clock::time_point now)
{
    if (state->settings_sent && now - *state->settings_sent >= state->bounds.settings_ack_timeout)
    {
        state->fail(settings_timeout);
    }
}

int terminate_session(session* state, std::uint32_t error)
{
    if (error != no_error)
    {
        state->fail(error);
    }
    else if (!state->local_goaway)
    {
        state->send_goaway(error);
    }
    return 0;
}

bool output_blocked(const session* state)
{
    return state->output_overflow;
}

std::uint64_t sent_data_bytes(const session* state)
{
    return state->data_bytes;
}

bool credit_starved(const session* state)
{
    return state->credit_starved;
}

int set_connection_receive_window(session* state, std::uint32_t size)
{
    if (size > initial_window)
    {
        std::string update;
        append_uint(update, size - initial_window, 4);
        state->send_frame(window_update, flag_none, 0, update, true);
        state->receive_window.available = size;
    }
    return 0;
}

int consume_connection(session* state, std::size_t size)
{
    state->credit(state->receive_window, 0, size);
    return 0;
}

int consume_stream(session* state, std::int32_t id, std::size_t size)
{
    if (const auto it = state->streams.find(id); it != state->streams.end() && !it->second.remote_closed)
    {
        state->credit(it->second.receive_window, id, size);
    }
    return 0;
}

int resume_data(session* state, std::int32_t id)
{
    if (const auto it = state->streams.find(id); it != state->streams.end())
    {
        it->second.deferred = false;
    }
    return 0;
}

void mark_data_finished(session* state, std::int32_t id)
{
    if (const auto it = state->streams.find(id); it != state->streams.end())
    {
        it->second.data_finished = true;
    }
}

int submit_settings(session* state, std::uint8_t flags, const setting* entries, std::size_t count)
{
    std::string payload;
    payload.reserve(count * 6);
    for (const auto& entry : std::span(entries, count))
    {
        append_uint(payload, static_cast<std::uint32_t>(entry.settings_id), 2);
        append_uint(payload, entry.value, 4);
        if (entry.settings_id == settings_initial_window_size)
        {
            state->advertised_receive_window = entry.value;
        }
    }
    state->send_frame(settings, flags, 0, payload);
    state->settings_sent = clock::now();
    return 0;
}

int submit_request(session* state, http::header_map fields, const data_provider* provider)
{
    if (!can_submit(state))
    {
        return err_callback_failure;
    }
    const auto id = static_cast<std::int32_t>(state->next_stream);
    state->next_stream += 2;
    auto& item = state->streams[id];
    item.pending_head = std::move(fields);
    item.head_request = item.pending_head.get(":method") == "HEAD";
    item.connect_request = item.pending_head.get(":method") == "CONNECT";
    item.send_window = state->peer_initial_window;
    item.receive_window.available = state->initial_receive_window;
    item.last_service = state->data_bytes;
    if (provider)
    {
        item.body = *provider;
    }
    state->local_requests.push_back(id);
    return id;
}

int submit_informational(session* state, std::int32_t id, const http::header_map& fields)
{
    state->send_headers(id, fields, flag_none);
    return 0;
}

int submit_response(
    session* state,
    std::int32_t id,
    const http::header_map& fields,
    const data_provider* provider,
    hpack_encoding* cached
)
{
    auto& item = state->streams.at(id);
    const auto flags = provider ? flag_none : flag_end_stream;
    if (cached)
    {
        state->send_header_block(id, state->encoder.encode(fields, *cached), flags);
    }
    else
    {
        state->send_headers(id, fields, flags);
    }
    if (provider)
    {
        item.body = *provider;
        item.last_service = state->data_bytes;
    }
    else
    {
        item.local_closed = true;
        // Closing invokes the application callback. Defer it until the driver returns from submission.
        if (item.remote_closed)
        {
            state->local_ends.push_back(id);
        }
    }
    return 0;
}

int submit_trailer(session* state, std::int32_t id, http::header_map fields)
{
    state->streams.at(id).pending_trailers = std::move(fields);
    return 0;
}

int submit_rst_stream(session* state, std::uint8_t, std::int32_t id, std::uint32_t error)
{
    state->local_resets.emplace_back(id, error);
    return 0;
}
} // namespace pace::http2::wire
