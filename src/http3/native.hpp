#pragma once

#include <pace/http3/protocol.hpp>
#include "http/priority.hpp"
#include "http/request_cache.hpp"
#include "http/response_head_cache.hpp"
#include "http3/frame.hpp"
#include "http3/qpack.hpp"
#include "http3/stream_nodes.hpp"
#include "http3/stream_table.hpp"
#include "http3/webtransport.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <compare>
#include <concepts>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>

namespace pace::http3::wire
{
using stream_id = std::int64_t;

inline constexpr std::uint64_t datagram_error = 0x33;
inline constexpr std::uint64_t datagram_setting = 0x33;
inline constexpr std::uint64_t no_error = 0x100;
inline constexpr std::uint64_t general_protocol_error = 0x101;
inline constexpr std::uint64_t internal_error = 0x102;
inline constexpr std::uint64_t stream_creation_error = 0x103;
inline constexpr std::uint64_t closed_critical_stream = 0x104;
inline constexpr std::uint64_t frame_unexpected = 0x105;
inline constexpr std::uint64_t frame_error = 0x106;
inline constexpr std::uint64_t excessive_load = 0x107;
inline constexpr std::uint64_t id_error = 0x108;
inline constexpr std::uint64_t settings_error = 0x109;
inline constexpr std::uint64_t missing_settings = 0x10a;
inline constexpr std::uint64_t request_rejected = 0x10b;
inline constexpr std::uint64_t request_cancelled = 0x10c;
inline constexpr std::uint64_t request_incomplete = 0x10d;
inline constexpr std::uint64_t message_error = 0x10e;

class connection_error : public http::protocol_error
{
public:
    std::uint64_t code;

    connection_error(std::uint64_t value, const char* message)
        : http::protocol_error(message)
        , code(value)
    {
    }
};

struct stream_error
{
    std::uint64_t code;
};

struct body_chunk
{
    std::string_view bytes;
    const http::header_map* trailers = nullptr;
    bool fin = false;
    bool notify_consumed = false;
    bool large_frames = false;
    // Borrowed for the same interval as bytes. A retained QUIC frame
    // takes its own reference before reporting any consumed payload.
    const std::shared_ptr<const std::string>* backing = nullptr;
};

inline constexpr std::array<std::string_view, 6>
    pseudo_names{":method", ":scheme", ":authority", ":path", ":protocol", ":status"};

constexpr std::size_t pseudo_index(std::string_view name) noexcept
{
    // Compare against a fixed set of literals so each comparison can use its known length.
    for (std::size_t i = 0; i < pseudo_names.size(); ++i)
    {
        if (name == pseudo_names[i])
        {
            return i;
        }
    }
    return pseudo_names.size();
}

// An initial request owns only regular fields in its header map. Keep pseudo-field presence separate
// from the value because even an empty or misplaced pseudo-field must be checked.
struct decoded_request
{
    std::array<std::string, pseudo_names.size() - 1> pseudo;
    http::header_map fields;
    std::size_t bytes = 0, count = 0;
    static_assert(pseudo_names.size() <= 16);
    std::uint16_t seen = 0;
    bool site_host = false;
    bool invalid = false, never_index_host = false;
    // Set on delivery, even when the field section came from a cache.
    bool ends_stream = false;

    // Keep the counter in the request's spare byte. After saturation
    // the general field validator simply checks the remaining fields.
    std::uint8_t checked = 0;

    std::span<const http::header_field> unchecked() const noexcept
    {
        return std::span(fields).subspan(checked);
    }

    void add(std::string_view name, std::string_view value, bool never_index);

private:
    friend struct detail::request_sink;

    // The QPACK decoder accounts for an entire field section together.
    void append(std::string_view name, std::string_view value, bool never_index);
    void append_ordinary(std::string_view name, std::string_view value, bool never_index, bool checked_value = false);
    void append_regular(std::string_view name, std::string_view value, bool never_index);
};

// The events of one connection, which the engine calls directly. A stream_error the handler throws resets that
// stream (on_reset); a connection_error or any other exception leaves the engine call that raised the event.
template <class Handler>
concept engine_handler = requires(
    Handler& handler,
    stream_id id,
    http::header_map fields,
    std::string_view bytes,
    std::size_t size,
    std::uint64_t code,
    bool flag
) {
    // A decoded field section; `flag` marks trailers.
    handler.on_headers(id, std::move(fields), flag);
    // DATA payload. The handler returns the bytes the engine credits to the peer now; it credits the rest itself.
    { handler.on_data(id, bytes) } -> std::convertible_to<std::size_t>;
    // The request stream ended after a complete message.
    handler.on_end_stream(id);
    // The transport took `size` bytes of a body supplied with body_chunk::notify_consumed.
    handler.on_output_consumed(id, size);
    // The engine resets a stream with this code.
    handler.on_reset(id, code);
    // A GOAWAY frame and its identifier.
    handler.on_goaway(id);
    // Stream bytes QPACK held while a field section was blocked are consumed; credit them to the peer.
    handler.on_credit(id, size);
    // The next part of a stream's body.
    { handler.provide(id) } -> std::same_as<body_chunk>;
};

// A handler that takes WebTransport streams (draft-ietf-webtrans-http3): the peer opened stream `id` for session
// `session` and these bytes follow its header; the engine reads nothing more from the stream.
template <class Handler>
concept webtransport_handler = requires(Handler& handler, stream_id id, std::uint64_t session, std::string_view bytes) {
    handler.on_webtransport_stream(id, session, bytes, true);
};

// A server handler that takes a request's initial field section before it is split into a header map.
template <class Handler>
concept request_handler =
    requires(Handler& handler, stream_id id, decoded_request& head) { handler.on_request(id, head); };

struct output
{
    std::array<std::string_view, 2> chunks{};
    stream_id id = -1;
    bool fin = false;
    const std::shared_ptr<const std::string>* backing = nullptr;
};

// The protocol-managed fields of a final response, after applying its method and status semantics.
struct response_head
{
    unsigned status = 0;
    std::optional<std::uint64_t> length;
    std::string content_type;
    // The Date value, an IMF-fixdate; all zero sends none.
    std::array<char, 29> date{};

    bool operator==(const response_head&) const = default;
    http::header_map fields() const;
};

namespace detail
{
inline constexpr std::uint64_t data_frame = 0, headers_frame = 1, settings_frame = 4, push_promise = 5,
                               goaway_frame = 7, max_push_id = 0xd, cancel_push = 3, priority_request = 0xf0700,
                               priority_push = 0xf0701;
inline constexpr std::uint64_t control_stream = 0, push_stream = 1, encoder_stream = 2, decoder_stream = 3;
inline constexpr std::uint64_t qpack_capacity = 1, field_section_size = 6, qpack_blocked = 7, connect_protocol = 8;
inline constexpr std::size_t data_chunk_size = 16384;
// Leave 1 KiB per pair for packet and frame headers, ACKs and the response head.
inline constexpr std::size_t large_data_chunk_size = 2 * data_chunk_size - 512;
inline constexpr std::size_t fair_interval = std::size_t{64} * 1024;
inline constexpr std::size_t solo_data_size = 4 * fair_interval;

inline bool reserved_frame(std::uint64_t type)
{
    return type == 2 || type == 6 || type == 8 || type == 9;
}

inline std::uint64_t identifier(std::string_view& bytes)
{
    std::uint64_t value = 0;
    if (!read_varint(bytes, value))
    {
        throw connection_error(frame_error, "HTTP/3 frame lacks an identifier");
    }
    return value;
}

inline void setting(std::string& bytes, std::uint64_t id, std::uint64_t value)
{
    write_varint(bytes, id);
    write_varint(bytes, value);
}

struct input_stream
{
    std::optional<std::uint64_t> type;
    std::optional<frame_header> frame;
    std::string partial, payload;
    std::optional<qpack::prefix> blocked_prefix;
    std::string after_blocked;
    bool fin_while_blocked = false;
    bool got_head = false, got_trailers = false, rejected = false;
    bool priority_update = false, tunnel = false, framed = false;
    // Tracks queue membership even when the output record is reset.
    bool scheduled = false;
    http::priority_parameters priority;
};

// Keep a typical static response's HEADERS and first DATA prefix together.
// Share the storage with the string used for larger field sections.
struct inline_framing
{
    std::array<char, 127> data{};
    std::uint8_t used = 0;

    // The caller reserves the entire prefix before writing any bytes.
    void push_back(char byte)
    {
        data[used++] = byte;
    }

    void append(std::string_view part)
    {
        std::ranges::copy(part, data.begin() + used);
        used = static_cast<std::uint8_t>(used + part.size());
    }
};

struct output_framing
{
    std::variant<inline_framing, std::string> storage;

    std::string_view bytes() const noexcept
    {
        if (const auto* local = std::get_if<inline_framing>(&storage))
        {
            return {local->data.data(), local->used};
        }
        return std::get<std::string>(storage);
    }

    void append(std::string_view part)
    {
        if (auto* local = std::get_if<inline_framing>(&storage))
        {
            if (part.size() <= local->data.size() - local->used)
            {
                local->append(part);
                return;
            }
            // A partially written informational head can precede the final
            // head. Keep its complete prefix so the write offset stays valid.
            std::string expanded;
            expanded.reserve(local->used + part.size());
            expanded.append(local->data.data(), local->used).append(part);
            storage = std::move(expanded);
            return;
        }
        std::get<std::string>(storage).append(part);
    }

    void clear() noexcept
    {
        if (auto* local = std::get_if<inline_framing>(&storage))
        {
            local->used = 0;
            return;
        }
        storage.emplace<inline_framing>();
    }
};

struct output_stream
{
    output_framing framing;
    std::string_view body;
    const std::shared_ptr<const std::string>* backing = nullptr;
    std::size_t offset = 0, body_slice_remaining = 0;
    const http::header_map* trailers = nullptr;
    std::size_t last_service = 0;
    bool needs_body = false, fin = false, deferred = false, blocked = false, head_pending = false, notify = false;
    bool large_frames = false;
    // Further 16 KiB service slices covered by the current DATA header.
    std::uint8_t continuations = 0;

    output offer(stream_id id) const
    {
        const auto count = body_slice_remaining;
        return {
            {framing.bytes().substr(offset), body.substr(0, count)},
            id,
            fin && count == body.size(),
            count ? backing : nullptr,
        };
    }
};

// Both halves have the same lifetime. The scheduler may hold a pointer until close removes the stream.
struct wire_stream
{
    input_stream input;
    output_stream output;
    bool has_input = false, has_output = false;

    input_stream& receive()
    {
        has_input = true;
        return input;
    }

    output_stream& send()
    {
        has_output = true;
        return output;
    }
};

// Collects a request's initial field section.
struct request_sink
{
    using known_field = qpack::field_sink::known_field;
    decoded_request& head;
    bool never_indexed = false;

    explicit request_sink(decoded_request& value)
        : head(value)
    {
    }

    void field(std::string_view name, std::string_view value, bool never_index)
    {
        if constexpr (http::detail::cache_request_fields)
        {
            never_indexed |= never_index;
        }
        head.append(name, value, never_index);
    }

    void ordinary(std::string_view name, std::string_view value, bool never_index)
    {
        if constexpr (http::detail::cache_request_fields)
        {
            never_indexed |= never_index;
        }
        head.append_ordinary(name, value, never_index);
    }

    void indexed(known_field key, std::string_view name, std::string_view value)
    {
        if (key >= known_field::ordinary)
        {
            if (key == known_field::ordinary)
            {
                head.append_ordinary(name, value, false, true);
            }
            else
            {
                head.append(name, value, false);
            }
            return;
        }
        // Duplicate and ordering checks are specific to this request.
        static constexpr std::array
            slots{pseudo_index(":method"), pseudo_index(":scheme"), pseudo_index(":path"), pseudo_index(":authority")};
        const auto slot = slots[static_cast<unsigned>(key)];
        if (!head.fields.empty() || (head.seen & (1U << slot)))
        {
            head.invalid = true;
            return;
        }
        head.seen |= 1U << slot;
        head.pseudo[slot] = value;
        if (key == known_field::site_authority)
        {
            head.site_host = true;
            head.never_index_host = false;
        }
    }
};

// The state of one connection, and the parts of the protocol that raise no handler event.
struct engine_state
{
    bool server;
    limits bounds;
    bool datagrams_enabled;
    qpack compression;

    // Retain at most one small repeated request field section per connection.
    // Dynamic entries are immutable. With the same absolute prefix and no
    // eviction, new inserts cannot change what this section references.
    struct remembered_request
    {
        std::string block;
        qpack::prefix reference;
        std::uint64_t evicted;
        decoded_request fields;

        void copy_to(decoded_request& head) const;
    };

    std::unique_ptr<remembered_request> previous_request;
    std::size_t previous_hash{};

    void read_request(std::string_view block, qpack::prefix prefix, decoded_request& head)
    {
        if (http::detail::cache_request_fields && previous_request
            && previous_request->reference.required == prefix.required
            && previous_request->reference.base == prefix.base
            && (!prefix.required || previous_request->evicted == compression.eviction_count())
            && previous_request->block == block && previous_request->fields.count <= bounds.max_header_fields
            && previous_request->fields.bytes <= bounds.max_header_bytes)
        {
            previous_request->copy_to(head);
            return;
        }
        request_sink sink(head);
        compression.decode(block, prefix, bounds.max_header_bytes, bounds.max_header_fields, sink);
        if (!http::detail::cache_request_fields || head.invalid || sink.never_indexed || block.size() > 512
            || head.bytes > 1024 || head.count > 16)
        {
            return;
        }
        // Admit only after repetition. A hash collision can change which section
        // we keep, but a hit above always compares every encoded byte.
        const auto hash = std::hash<std::string_view>{}(block);
        if (std::exchange(previous_hash, hash) == hash
            && std::ranges::none_of(head.fields, [](const auto& field) { return qpack::sensitive(field.name); }))
        {
            previous_request =
                std::make_unique<remembered_request>(std::string(block), prefix, compression.eviction_count(), head);
        }
    }

    struct encoded_head
    {
        response_head head;
        std::string frame;
        std::size_t size = 0;
        http::header_map extra{};
        // End of HEADERS in a reusable frame, or the insertion point
        // for a fresh Content-Length between constant field fragments.
        std::size_t boundary = 0;

        bool matches(const response_head& candidate, const http::header_map* supplied) const
        {
            if (frame.empty() || head != candidate)
            {
                return false;
            }
            if (!supplied)
            {
                return extra.empty();
            }
            return std::ranges::equal(
                extra,
                *supplied,
                [](const auto& a, const auto& b) { return !b.never_index && a.name == b.name && a.value == b.value; }
            );
        }
    };

    encoded_head last_head;
    http::detail::shared_head_cache<encoded_head> shared_heads;

    stream_nodes wire_nodes, scheduler_nodes;
    stream_table<wire_stream> streams;

    // Among streams of equal urgency, non-incremental responses go first.
    // The last key component keeps the original stream-ID tie break.
    struct schedule_key
    {
        unsigned urgency;
        bool incremental;
        stream_id id;

        schedule_key(stream_id value, http::priority_parameters priority)
            : urgency(priority.urgency)
            , incremental(priority.incremental)
            , id(value)
        {
        }

        auto operator<=>(const schedule_key&) const = default;
    };

    using schedule = stream_map<schedule_key, wire_stream*>;
    schedule sendable{schedule::allocator_type{scheduler_nodes}};
    // The application normally submits one urgency class in stream-ID order.
    // Its eligible streams are already ordered in streams. Reuse the stable
    // rows and their scheduled flags instead of allocating a tree node per reply.
    using ready_row = stream_table<wire_stream>::iterator;
    ready_row first_ready{};
    stream_id highest_ready{}; // An upper bound until the run drains.
    std::size_t in_order{};
    std::map<stream_id, http::priority_parameters> priorities;
    std::array<stream_id, 3> local{-1, -1, -1}, peer{-1, -1, -1};
    std::string control_output, encoder_output, decoder_output;
    std::optional<std::uint64_t> peer_goaway, sent_goaway, push_limit;
    std::uint64_t peer_field_limit = max_varint, bidi_limit = 64;
    stream_id next_request = 0;
    bool got_settings = false, connect = false, peer_datagrams = false;
    // WebTransport: offered by this endpoint, and SETTINGS_WT_ENABLED received from the peer.
    bool webtransport_local = false, webtransport_peer = false;
    std::size_t blocked_count = 0, blocked_bytes = 0;
    std::size_t clock = 0, sent_body_bytes = 0, fair_at = 0;
    std::array<stream_id, 8> last_incremental{};

    engine_state(
        bool is_server,
        const limits& value,
        bool datagrams,
        std::size_t idle_nodes,
        stream_nodes* shared_nodes = nullptr
    )
        : server(is_server)
        , bounds(value)
        , datagrams_enabled(datagrams)
        , compression(value.max_dynamic_table_bytes)
        , wire_nodes(idle_nodes)
        , scheduler_nodes(idle_nodes)
        , streams(shared_nodes ? *shared_nodes : wire_nodes)
    {
        last_incremental.fill(-1);
    }

    void check_control_output() const
    {
        if (control_output.size() + encoder_output.size() + decoder_output.size() > bounds.max_control_bytes)
        {
            throw connection_error(excessive_load, "HTTP/3 control output limit");
        }
    }

    void settings(std::string_view payload)
    {
        std::set<std::uint64_t> keys;
        std::uint64_t capacity = 0;
        std::uint64_t blocked = 0;
        while (!payload.empty())
        {
            const auto key = identifier(payload);
            const auto value = identifier(payload);
            if (!keys.insert(key).second || (key >= 2 && key <= 5))
            {
                throw connection_error(settings_error, "HTTP/3 duplicate or reserved setting");
            }
            switch (key)
            {
                case qpack_capacity:
                    capacity = value;
                    break;
                case field_section_size:
                    peer_field_limit = value;
                    break;
                case qpack_blocked:
                    blocked = value;
                    break;
                case datagram_setting:
                    if (value > 1)
                    {
                        throw connection_error(settings_error, "HTTP/3 invalid DATAGRAM setting");
                    }
                    peer_datagrams = value == 1;
                    break;
                case webtransport_wire::enabled_setting:
                case webtransport_wire::enabled_setting_draft16:
                    // Draft 17 section 3.1: a client treats a value above 1 as an error, a server ignores it.
                    if (value > 1 && !server)
                    {
                        throw connection_error(settings_error, "HTTP/3 invalid WebTransport setting");
                    }
                    webtransport_peer = webtransport_peer || value == 1;
                    break;
                case connect_protocol:
                    if (value > 1)
                    {
                        throw connection_error(settings_error, "HTTP/3 invalid extended CONNECT setting");
                    }
                    // Only a server's value enables extended CONNECT. A server ignores a client's, which some clients
                    // (picoquic) send; RFC 9220 and RFC 8441 define no meaning for it.
                    connect = !server && value == 1;
                    break;
                default:
                    break;
            }
        }
        compression.peer_settings(capacity, blocked);
        got_settings = true;
    }

    [[nodiscard]] std::size_t queued() const noexcept
    {
        return in_order + sendable.size();
    }

    [[nodiscard]] wire_stream* front_stream(stream_id id) const noexcept
    {
        if (in_order)
        {
            return first_ready->first == id ? &first_ready->second : nullptr;
        }
        return !sendable.empty() && sendable.begin()->first.id == id ? sendable.begin()->second : nullptr;
    }

    // Only used when at least one more scheduled row follows.
    static ready_row next_ready(ready_row it)
    {
        do
        {
            ++it;
        } while (!it->second.input.scheduled);
        return it;
    }

    bool include_ready(stream_id id, const wire_stream& stream)
    {
        const auto priority = stream.input.priority;
        if (id < 0 || priority.incremental)
        {
            return false;
        }
        if (!in_order)
        {
            first_ready = streams.find(id);
            highest_ready = id;
        }
        else
        {
            // Bound the work even if a peer fills a gap with idle streams.
            constexpr auto span = stream_id{128} * 4;
            const auto highest = std::max(id, highest_ready);
            if (priority.urgency != first_ready->second.input.priority.urgency
                || highest - std::min(id, first_ready->first) >= span)
            {
                return false;
            }
            if (id < first_ready->first)
            {
                first_ready = streams.find(id);
            }
            highest_ready = highest;
        }
        ++in_order;
        return true;
    }

    // A different class, a live priority update or a sparse range needs
    // the general ordering. Leave the run intact until every node exists.
    void index_ready()
    {
        if (!in_order)
        {
            return;
        }
        schedule pending{schedule::allocator_type{scheduler_nodes}};
        auto it = first_ready;
        for (auto left = in_order; left; --left)
        {
            auto& [id, stream] = *it;
            pending.emplace_hint(pending.end(), schedule_key{id, stream.input.priority}, &stream);
            if (left > 1)
            {
                it = next_ready(it);
            }
        }
        sendable.swap(pending);
        in_order = 0;
    }

    void schedule_output(stream_id id, wire_stream& stream)
    {
        if (!stream.input.scheduled)
        {
            if (!sendable.empty() || !include_ready(id, stream))
            {
                index_ready();
                sendable.emplace_hint(sendable.end(), schedule_key{id, stream.input.priority}, &stream);
            }
            stream.input.scheduled = true;
        }
    }

    void unschedule(stream_id id, input_stream& input)
    {
        if (!std::exchange(input.scheduled, false))
        {
            return;
        }
        if (in_order)
        {
            if (--in_order && first_ready->first == id)
            {
                first_ready = next_ready(first_ready);
            }
        }
        else if (sendable.begin()->first.id == id)
        {
            sendable.erase(sendable.begin());
        }
        else
        {
            sendable.erase(schedule_key{id, input.priority});
        }
    }

    void set_priority(stream_id id, input_stream& input, http::priority_parameters value)
    {
        // A live request can change priority while already queued. Reuse its
        // node and leave blocked, deferred and not-yet-answered streams out.
        if (input.priority.urgency == value.urgency && input.priority.incremental == value.incremental)
        {
            return;
        }
        if (input.scheduled)
        {
            index_ready();
            auto node = sendable.extract(schedule_key{id, input.priority});
            node.key() = schedule_key{id, value};
            sendable.insert(std::move(node));
        }
        input.priority = value;
    }

    void priority(std::uint64_t type, std::string_view payload)
    {
        if (!server)
        {
            throw connection_error(frame_unexpected, "HTTP/3 PRIORITY_UPDATE from server");
        }
        const auto target = identifier(payload);
        if (type == priority_push || (target & 3) != 0 || target / 4 >= bidi_limit)
        {
            throw connection_error(id_error, "HTTP/3 invalid priority element");
        }
        const auto id = static_cast<stream_id>(target);
        if (auto found = streams.find(id); found != streams.end() && found->second.has_input)
        {
            set_priority(id, found->second.input, http::parse_priority(payload));
            found->second.input.priority_update = true;
        }
        else if (id >= next_request)
        {
            if (!priorities.contains(id) && priorities.size() >= bounds.max_concurrent_streams)
            {
                throw connection_error(excessive_load, "HTTP/3 idle priority limit");
            }
            priorities.insert_or_assign(id, http::parse_priority(payload));
        }
    }

    void start_frame(input_stream& stream, frame_header header) const
    {
        if (reserved_frame(header.type))
        {
            throw connection_error(frame_unexpected, "HTTP/3 reserved frame type");
        }
        if (stream.type == control_stream)
        {
            if (!got_settings && header.type != settings_frame)
            {
                throw connection_error(missing_settings, "HTTP/3 expected SETTINGS first");
            }
            if ((got_settings && header.type == settings_frame) || header.type == data_frame
                || header.type == headers_frame || header.type == push_promise)
            {
                throw connection_error(frame_unexpected, "HTTP/3 unexpected frame on control stream");
            }
            const bool known = header.type == settings_frame || header.type == goaway_frame
                               || header.type == max_push_id || header.type == cancel_push
                               || header.type == priority_request || header.type == priority_push;
            if (known && header.length > bounds.max_control_bytes)
            {
                throw connection_error(excessive_load, "HTTP/3 control frame limit");
            }
            return;
        }
        if (stream.tunnel && (header.type == headers_frame || header.type == push_promise))
        {
            throw connection_error(frame_unexpected, "HTTP/3 unexpected frame in CONNECT tunnel");
        }
        switch (header.type)
        {
            case data_frame:
                if (!stream.got_head || stream.got_trailers)
                {
                    throw connection_error(frame_unexpected, "HTTP/3 DATA outside body");
                }
                return;
            case headers_frame:
                if (stream.got_trailers)
                {
                    throw connection_error(frame_unexpected, "HTTP/3 HEADERS after trailers");
                }
                if (header.length > bounds.max_header_bytes * std::uint64_t{4} + 16)
                {
                    throw stream_error{excessive_load};
                }
                return;
            case push_promise:
                throw connection_error(server ? frame_unexpected : id_error, "HTTP/3 PUSH_PROMISE is unavailable");
            case settings_frame:
            case goaway_frame:
            case max_push_id:
            case cancel_push:
            case priority_request:
            case priority_push:
                throw connection_error(frame_unexpected, "HTTP/3 control frame on request stream");
            default:
                return;
        }
    }

    std::size_t block_field(
        input_stream& stream,
        qpack::prefix prefix,
        std::string_view block,
        std::string_view remaining,
        bool fin
    )
    {
        const auto count = block.size() + remaining.size();
        const auto advertised = bounds.max_qpack_blocked_bytes
                                    ? std::min(bounds.max_qpack_blocked_streams, bounds.max_concurrent_streams)
                                    : 0;
        if (blocked_count == advertised)
        {
            throw qpack::error(qpack::error_code::decompression);
        }
        if (count > bounds.max_qpack_blocked_bytes - blocked_bytes)
        {
            throw stream_error{excessive_load};
        }
        ++blocked_count;
        blocked_bytes += count;
        stream.blocked_prefix = prefix;
        stream.fin_while_blocked = fin;
        stream.after_blocked.assign(remaining);
        stream.payload.assign(block);
        return remaining.size();
    }

    static std::size_t field_size(const http::header_map& fields)
    {
        std::size_t size = 0;
        for (const auto& field : fields)
        {
            size += field.name.size() + field.value.size() + 32;
        }
        return size;
    }

    std::string headers(stream_id id, const http::header_map& fields, std::size_t size)
    {
        if (size > peer_field_limit)
        {
            throw stream_error{request_cancelled};
        }
        auto block = compression.encode(
            static_cast<std::uint64_t>(id),
            fields,
            encoder_output,
            bounds.max_control_bytes - control_output.size() - decoder_output.size()
        );
        std::string result;
        append_frame(result, headers_frame, block);
        return result;
    }

    std::string headers(stream_id id, const http::header_map& fields)
    {
        return headers(id, fields, field_size(fields));
    }

    output_stream& queue_head(stream_id id, std::string_view frame, bool has_body)
    {
        auto& stream = streams[id];
        auto& output = stream.send();
        output.framing.append(frame);
        output.head_pending = true;
        output.needs_body = has_body;
        output.fin = !has_body;
        schedule_output(id, stream);
        return output;
    }

    // Keep only constant, static-table field bytes. In uncached mode the
    // ordinary-response slot never contains a body length or a frame prefix.
    void remember_constants(stream_id id, response_head head)
    {
        head.length.reset();
        auto fields = head.fields();
        const auto size = field_size(fields);
        static_assert(qpack::min_dynamic_value_size > std::tuple_size_v<decltype(response_head::date)>);
        const auto encode = [&](const http::header_map& part)
        {
            // All field values are shorter than the dynamic insertion threshold.
            // Each block therefore begins with a zero Required Insert Count and Base.
            auto block = compression.encode(static_cast<std::uint64_t>(id), part, encoder_output, 0);
            block.erase(0, 2);
            return block;
        };
        auto bytes = encode({fields.front()});
        const auto boundary = bytes.size();
        fields.erase_if([](const auto& field) { return field.name == ":status"; });
        bytes.append(encode(fields));
        last_head = encoded_head{std::move(head), std::move(bytes), size, {}, boundary};
    }

    output_stream* queue_current(stream_id id, std::optional<std::uint64_t> length, bool has_body, bool immediate)
    {
        const auto& fixed = last_head.head;
        auto size = last_head.size;
        auto count = std::size_t{1} + (fixed.date.front() != 0) + !fixed.content_type.empty();
        std::array<char, 2 + std::numeric_limits<std::uint64_t>::digits10 + 1> literal{};
        std::size_t used = 0;
        if (length)
        {
            // RFC 9204 Appendix A, entry 4. For nonzero values write a
            // literal with a static name reference and fresh decimal digits.
            if (!*length)
            {
                literal[0] = static_cast<char>(0xc4);
                used = 1;
                size += 1;
            }
            else
            {
                const auto* end = std::to_chars(literal.data() + 2, literal.data() + literal.size(), *length).ptr;
                used = static_cast<std::size_t>(end - literal.data());
                literal[0] = static_cast<char>(0x54);
                literal[1] = static_cast<char>(used - 2);
                size += used - 2;
            }
            size += 32 + std::string_view("content-length").size();
            ++count;
        }
        if (size > bounds.max_header_bytes || count > bounds.max_header_fields)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        if (size > peer_field_limit)
        {
            return nullptr;
        }

        const std::string_view bytes = last_head.frame;
        const auto emit = [&](auto& out)
        {
            write_varint(out, headers_frame);
            write_varint(out, 2 + bytes.size() + used);
            out.push_back('\0');
            out.push_back('\0');
            out.append(bytes.substr(0, last_head.boundary));
            out.append(std::string_view(literal.data(), used));
            out.append(bytes.substr(last_head.boundary));
            if (immediate && length)
            {
                write_varint(out, data_frame);
                write_varint(out, *length);
            }
        };
        auto& item = queue_head(id, {}, has_body);
        auto* local = std::get_if<inline_framing>(&item.framing.storage);
        // Two type bytes, at most two eight-byte QUIC lengths and two
        // QPACK prefix bytes. A pending informational head may take space.
        constexpr std::size_t max_prefix = 2 + 2 * 8 + 2;
        if (local && bytes.size() <= local->data.size()
            && bytes.size() + used + max_prefix <= local->data.size() - local->used)
        {
            emit(*local);
        }
        else
        {
            std::string extra;
            emit(extra);
            item.framing.append(extra);
        }
        return &item;
    }

    auto choose_priority()
    {
        auto best = sendable.begin();
        if (sendable.size() < 2)
        {
            return best;
        }
        if (sent_body_bytes - fair_at >= fair_interval)
        {
            // The periodic fairness turn ignores priorities. Preserve the
            // stream-ID order for responses last served at the same time.
            const auto& last = sendable.rbegin()->first;
            // Within one priority class, the first unserved stream wins both comparisons.
            const bool ordered = best->first.urgency == last.urgency && best->first.incremental == last.incremental;
            for (auto next = std::next(best); next != sendable.end(); ++next)
            {
                if (ordered && best->second->output.last_service == 0)
                {
                    break;
                }
                const auto a = next->second->output.last_service;
                const auto b = best->second->output.last_service;
                if (a < b || (a == b && next->first.id < best->first.id))
                {
                    best = next;
                }
            }
            return best;
        }
        auto key = best->first;
        if (key.incremental && key.id <= last_incremental[key.urgency])
        {
            key.id = last_incremental[key.urgency];
            const auto next = sendable.upper_bound(key);
            if (next != sendable.end() && next->first.urgency == key.urgency)
            {
                return next;
            }
        }
        return best;
    }

    struct output_selection
    {
        stream_id id{};
        wire_stream* stream{};
    };

    output_selection choose()
    {
        if (in_order)
        {
            // The oldest service wins a fairness turn. Iterating rows
            // in ID order preserves the tie break, including new streams.
            auto best = first_ready;
            if (sent_body_bytes - fair_at >= fair_interval)
            {
                auto it = best;
                for (auto left = in_order; left > 1 && best->second.output.last_service; --left)
                {
                    it = next_ready(it);
                    if (it->second.output.last_service < best->second.output.last_service)
                    {
                        best = it;
                    }
                }
            }
            return {best->first, &best->second};
        }
        const auto it = choose_priority();
        return it == sendable.end() ? output_selection{} : output_selection{it->first.id, it->second};
    }

    std::string* control_buffer(stream_id id)
    {
        if (id == local[0])
        {
            return &control_output;
        }
        if (id == local[1])
        {
            return &encoder_output;
        }
        return id == local[2] ? &decoder_output : nullptr;
    }

    // The application side, which raises no handler event.

    void bind(const std::array<stream_id, 3>& ids)
    {
        local = ids;
        write_varint(control_output, control_stream);
        write_varint(encoder_output, encoder_stream);
        write_varint(decoder_output, decoder_stream);
        std::string values;
        setting(values, field_section_size, bounds.max_header_bytes);
        setting(values, qpack_capacity, bounds.max_dynamic_table_bytes);
        setting(
            values,
            qpack_blocked,
            bounds.max_qpack_blocked_bytes ? std::min(bounds.max_qpack_blocked_streams, bounds.max_concurrent_streams)
                                           : 0
        );
        if (server)
        {
            setting(values, connect_protocol, 1);
        }
        if (datagrams_enabled)
        {
            setting(values, datagram_setting, 1);
        }
        if (webtransport_local)
        {
            // Both versions this endpoint speaks (draft 17 section 7.1); their wire format is the same.
            setting(values, webtransport_wire::enabled_setting, 1);
            setting(values, webtransport_wire::enabled_setting_draft16, 1);
        }
        append_frame(control_output, settings_frame, values);
        check_control_output();
    }

    void submit_goaway(stream_id first_refused)
    {
        const auto id = static_cast<std::uint64_t>(first_refused);
        if (sent_goaway && id >= *sent_goaway)
        {
            return;
        }
        std::string bytes;
        write_varint(bytes, id);
        append_frame(control_output, goaway_frame, bytes);
        sent_goaway = id;
        check_control_output();
    }

    void submit_priority(stream_id id, std::string_view value)
    {
        std::string bytes;
        write_varint(bytes, static_cast<std::uint64_t>(id));
        bytes.append(value);
        append_frame(control_output, priority_request, bytes);
        check_control_output();
    }

    bool settings_received() const noexcept
    {
        return got_settings;
    }

    bool extended_connect() const noexcept
    {
        return connect;
    }

    bool datagrams() const noexcept
    {
        return datagrams_enabled && peer_datagrams;
    }

    // Before bind(): offer WebTransport and accept its streams. WebTransport needs HTTP Datagrams, so a connection
    // without QUIC DATAGRAM frames does not offer it.
    void enable_webtransport() noexcept
    {
        webtransport_local = datagrams_enabled;
    }

    // Whether WebTransport sessions may start: offered here and, on a client, by the server's SETTINGS.
    bool webtransport() const noexcept
    {
        return webtransport_local && (server || webtransport_peer);
    }

    bool blocked_input(stream_id id) const
    {
        if (!blocked_count)
        {
            return false;
        }
        const auto found = streams.find(id);
        return found != streams.end() && found->second.input.blocked_prefix.has_value();
    }

    void stop_output(stream_id id)
    {
        auto& stream = streams.at(id);
        auto& output = stream.send();
        output = {};
        output.blocked = true;
        unschedule(id, stream.input);
    }

    void peer_bidi_limit(std::uint64_t limit)
    {
        bidi_limit = limit;
        priorities.erase(priorities.begin(), priorities.lower_bound(next_request));
    }

    void open_request(stream_id id)
    {
        next_request = std::max(next_request, id + 4);
        if (auto saved = priorities.extract(id))
        {
            auto& stream = streams[id].receive();
            set_priority(id, stream, saved.mapped());
            stream.priority_update = true;
        }
    }

    void establish_tunnel(stream_id id)
    {
        streams[id].receive().tunnel = true;
    }

    void peer_reset(stream_id id)
    {
        if (std::ranges::find(peer, id) != peer.end() || std::ranges::find(local, id) != local.end())
        {
            throw connection_error(closed_critical_stream, "HTTP/3 reset critical stream");
        }
    }

    void charge_body(stream_id id, wire_stream& stream, std::size_t body)
    {
        stream.output.last_service = ++clock;
        if (body > detail::fair_interval)
        {
            // Extra full turns were only joined from an aligned boundary
            // with no competing stream. A short write may stop in any turn.
            fair_at = sent_body_bytes + (body - 1) / detail::fair_interval * detail::fair_interval;
        }
        else if (sent_body_bytes - fair_at >= detail::fair_interval)
        {
            fair_at = sent_body_bytes;
        }
        sent_body_bytes += body;
        if (stream.has_input)
        {
            const auto urgency = stream.input.priority.urgency;
            last_incremental[urgency] = id;
        }
    }

    void close(stream_id id, std::uint64_t code)
    {
        retire(id, code, 0);
    }

    // QUIC accepted the complete buffered reply, including FIN. No sender
    // will resume this stream, but the last body bytes still use a fair turn.
    void close_buffered(stream_id id, std::size_t final_body)
    {
        retire(id, no_error, final_body);
    }

    void retire(stream_id id, std::uint64_t code, std::size_t final_body)
    {
        auto removed = in_order && first_ready->first == id ? first_ready : streams.find(id);
        if (removed != streams.end())
        {
            if (final_body)
            {
                charge_body(id, removed->second, final_body);
            }
            auto& input = removed->second.input;
            unschedule(id, input);
            if (input.blocked_prefix)
            {
                --blocked_count;
                blocked_bytes -= input.payload.size() + input.after_blocked.size();
            }
            streams.erase(removed);
        }
        priorities.erase(id);
        if (code != no_error && (id & 2) == 0)
        {
            compression.cancel(static_cast<std::uint64_t>(id), decoder_output);
            check_control_output();
        }
    }

    void resume(stream_id id)
    {
        if (auto found = streams.find(id); found != streams.end() && found->second.has_output)
        {
            auto& stream = found->second;
            stream.output.deferred = false;
            if (!stream.output.blocked)
            {
                schedule_output(id, stream);
            }
        }
    }

    void block(stream_id id, bool blocked)
    {
        // The writer usually advances and then blocks the first scheduled stream.
        // Recheck its ID since a priority change can move the stream in between.
        auto* front = blocked ? front_stream(id) : nullptr;
        auto& stream = front ? *front : streams[id];
        auto& item = stream.send();
        item.blocked = blocked;
        if (blocked)
        {
            unschedule(id, stream.input);
        }
        else if ((id & 2) == 0 && (!item.deferred || !item.framing.bytes().empty()))
        {
            schedule_output(id, stream);
        }
    }

    bool control_pending() const
    {
        return !control_output.empty() || !encoder_output.empty() || !decoder_output.empty();
    }
};
} // namespace detail

// One HTTP/3 connection above QUIC: framing, QPACK, the control and QPACK streams, priorities and the limits. It
// performs no I/O. read(), write(), advance() and the submissions raise the events of Handler, an engine_handler, as
// they happen.
template <class Handler>
class engine : detail::engine_state
{
public:
    engine(
        bool server,
        const limits& bounds,
        Handler& handler,
        bool datagrams = true,
        std::size_t idle_nodes = stream_nodes::default_limit,
        stream_nodes* shared_nodes = nullptr
    )
        : engine_state(server, bounds, datagrams, idle_nodes, shared_nodes)
        , events_(handler)
    {
        static_assert(engine_handler<Handler>);
    }

    ~engine() = default;
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;

    using engine_state::bind;
    using engine_state::block;
    using engine_state::blocked_input;
    using engine_state::close;
    using engine_state::close_buffered;
    using engine_state::control_pending;
    using engine_state::datagrams;
    using engine_state::enable_webtransport;
    using engine_state::establish_tunnel;
    using engine_state::extended_connect;
    using engine_state::open_request;
    using engine_state::peer_bidi_limit;
    using engine_state::peer_reset;
    using engine_state::resume;
    using engine_state::settings_received;
    using engine_state::stop_output;
    using engine_state::submit_goaway;
    using engine_state::submit_priority;
    using engine_state::webtransport;

    [[nodiscard]] bool has_scheduled_output() const noexcept
    {
        return queued() != 0;
    }

    [[nodiscard]] std::size_t pending_framing(stream_id id) const
    {
        const auto it = streams.find(id);
        if (it == streams.end())
        {
            return 0;
        }
        const auto& output = it->second.output;
        return output.framing.bytes().size() - output.offset;
    }

    void submit_informational(stream_id id, const http::header_map& fields)
    {
        try
        {
            auto& stream = streams[id];
            stream.send().framing.append(headers(id, fields));
            schedule_output(id, stream);
        }
        catch (const stream_error& error)
        {
            events_.on_reset(id, error.code);
        }
    }

    void submit(stream_id id, const http::header_map& fields, bool has_body)
    {
        try
        {
            queue_head(id, headers(id, fields), has_body);
        }
        catch (const stream_error& error)
        {
            events_.on_reset(id, error.code);
        }
    }

    // A cached ordinary response includes no dynamic QPACK references.
    // Match all fields, including Date, before moving this reply's body to
    // the stream. A miss leaves both strings untouched for normal submission.
    [[nodiscard]] bool try_buffered(
        stream_id id,
        unsigned status,
        std::string_view type,
        std::string_view date,
        std::string& body,
        std::string& outgoing
    )
    {
        const auto& prior = last_head.head;
        if (prior.status != status || prior.content_type != type
            || date != std::string_view(prior.date.data(), prior.date.size()))
        {
            return false;
        }
        detail::output_stream* item = nullptr;
        if constexpr (http::detail::cache_request_fields)
        {
            if (last_head.boundary == last_head.frame.size() || prior.length != body.size())
            {
                return false;
            }
            if (last_head.size > peer_field_limit)
            {
                events_.on_reset(id, request_cancelled);
                return true;
            }
            item = &queue_head(id, last_head.frame, false);
        }
        else
        {
            if (last_head.frame.empty() || status == 204 || status == 205 || status == 304 || body.empty()
                || body.size() > detail::data_chunk_size)
            {
                return false;
            }
            item = queue_current(id, body.size(), false, true);
            if (!item)
            {
                events_.on_reset(id, request_cancelled);
                return true;
            }
        }
        outgoing = std::move(body);
        item->body = outgoing;
        item->body_slice_remaining = outgoing.size();
        return true;
    }

    void submit_generated(stream_id id, const response_head& head, bool has_body)
    {
        submit_generated(id, head, has_body, nullptr, [](auto&) {});
    }

    template <class Append>
    void submit_generated(
        stream_id id,
        const response_head& head,
        bool has_body,
        const http::header_map* extra,
        Append append
    )
    {
        if constexpr (!http::detail::cache_request_fields)
        {
            if (!extra && head.content_type.size() < qpack::min_dynamic_value_size)
            {
                const auto& prior = last_head.head;
                if (last_head.frame.empty() || prior.status != head.status || prior.date != head.date
                    || prior.content_type != head.content_type)
                {
                    remember_constants(id, head);
                }
                if (!queue_current(id, head.length, has_body, false))
                {
                    events_.on_reset(id, request_cancelled);
                }
                return;
            }
        }
        auto* cached = &last_head;
        if (extra)
        {
            cached = &shared_heads.candidate(
                head.length.value_or(0),
                [&](const encoded_head& prior) { return prior.frame.empty() || prior.head.length == head.length; }
            );
        }
        if ((http::detail::cache_request_fields || extra) && cached->matches(head, extra))
        {
            // SETTINGS can arrive after the first response.
            if (cached->size > peer_field_limit)
            {
                events_.on_reset(id, request_cancelled);
                return;
            }
            // Even a HEAD response can share the same advertised length.
            queue_head(id, std::string_view(cached->frame).substr(0, cached->boundary), has_body);
            return;
        }
        if (head.content_type.size() > bounds.max_header_bytes)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        auto fields = head.fields();
        const auto managed = fields.size();
        append(fields);
        const auto size = field_size(fields);
        if (size > bounds.max_header_bytes || fields.size() > bounds.max_header_fields)
        {
            throw std::invalid_argument("HTTP/3 outbound header limit");
        }
        try
        {
            auto frame = headers(id, fields, size);
            queue_head(id, frame, has_body);
            // Only reuse fully validated sections that cannot reference the dynamic table.
            // Do not retain sensitive, discarded or explicitly never-indexed fields.
            if ((http::detail::cache_request_fields || (extra && http::detail::file_metadata_only(*extra)))
                && (!extra || fields.size() == managed + extra->size())
                && std::ranges::all_of(
                    fields,
                    [](const auto& field)
                    {
                        return !field.never_index && field.name.size() <= 64
                               && field.value.size() < qpack::min_dynamic_value_size && !qpack::sensitive(field.name);
                    }
                ))
            {
                const auto header_size = frame.size();
                if (!extra && has_body && head.length && *head.length && *head.length <= detail::data_chunk_size)
                {
                    write_varint(frame, detail::data_frame);
                    write_varint(frame, *head.length);
                }
                *cached = encoded_head{head, std::move(frame), size, extra ? *extra : http::header_map{}, header_size};
            }
        }
        catch (const stream_error& error)
        {
            events_.on_reset(id, error.code);
        }
    }

    // Reads stream bytes and returns those the engine credits to the peer now.
    std::size_t read(stream_id id, std::string_view bytes, bool fin)
    {
        try
        {
            return read_stream(id, bytes, fin);
        }
        catch (const qpack::error& error)
        {
            throw connection_error(static_cast<std::uint64_t>(error.code), error.what());
        }
    }

    output write()
    {
        if (control_pending())
        {
            for (const auto id : local)
            {
                auto* bytes = control_buffer(id);
                if (bytes && !bytes->empty() && !streams[id].send().blocked)
                {
                    return {{*bytes}, id, false};
                }
            }
        }
        while (true)
        {
            const auto [id, selected] = choose();
            if (!selected)
            {
                return {};
            }
            auto& item = selected->output;
            // A buffered DATA slice is already framed. A short write must
            // present exactly its remaining prefix and body on the next turn.
            if (item.body_slice_remaining)
            {
                item.head_pending = false;
                return item.offer(id);
            }
            try
            {
                if (item.framing.bytes().empty() && item.body.empty() && item.trailers)
                {
                    item.framing.storage = headers(id, *std::exchange(item.trailers, nullptr));
                    item.fin = true;
                }
                if ((item.head_pending || item.framing.bytes().empty()) && item.body.empty() && item.needs_body
                    && !item.deferred)
                {
                    prepare_body(id, item);
                }
                item.head_pending = false;
                if (item.deferred && item.framing.bytes().empty())
                {
                    unschedule(id, selected->input);
                    continue;
                }
                if (!item.body.empty())
                {
                    auto limit = detail::data_chunk_size;
                    if (item.large_frames && !selected->input.priority.incremental
                        && item.body.size() >= detail::fair_interval)
                    {
                        // A larger DATA frame must not postpone another ready stream's fairness turn.
                        const auto served = sent_body_bytes - fair_at;
                        if (queued() == 1)
                        {
                            limit = detail::large_data_chunk_size;
                        }
                        else if (served < detail::fair_interval)
                        {
                            limit = std::min(detail::large_data_chunk_size, detail::fair_interval - served);
                        }
                    }
                    item.body_slice_remaining = std::min(item.body.size(), limit);
                    if (item.continuations)
                    {
                        --item.continuations;
                    }
                    else
                    {
                        auto length = item.body_slice_remaining;
                        // For immutable replies a single bounded DATA frame can
                        // span successive writes. Keep the scheduling quantum,
                        // queue checks and partial-write cursor unchanged.
                        if (item.backing && item.fin && !item.large_frames && !item.notify && item.body.size() > limit)
                        {
                            const bool alone = queued() == 1 && !selected->input.priority.incremental;
                            length = std::min(item.body.size(), alone ? detail::solo_data_size : detail::fair_interval);
                            item.continuations = static_cast<std::uint8_t>((length - 1) / detail::data_chunk_size);
                        }
                        std::string prefix;
                        write_varint(prefix, detail::data_frame);
                        write_varint(prefix, length);
                        item.framing.append(prefix);
                    }
                }
                if (item.framing.bytes().empty() && item.body.empty() && item.trailers)
                {
                    continue;
                }
                return item.offer(id);
            }
            catch (const stream_error& error)
            {
                item.deferred = true;
                unschedule(id, selected->input);
                events_.on_reset(id, error.code);
            }
        }
    }

    // Consecutive slices of the same immutable DATA frame can share one
    // transport write. Only join slices that the scheduler would serve next.
    // Leave the cursor untouched until QUIC reports how much it accepted.
    std::size_t extend_body(output& offer, std::uint64_t room, std::size_t slots, bool credit_limited = false) const
    {
        constexpr auto slice = detail::data_chunk_size;
        const auto first = offer.chunks[1].size();
        if (!offer.backing || offer.fin || !first || first > slice)
        {
            return 0;
        }
        const auto* stream = front_stream(offer.id);
        if (!stream || stream->input.priority.incremental)
        {
            return 0;
        }
        const auto& item = stream->output;
        const auto served = sent_body_bytes - fair_at;
        const auto spent = served < detail::fair_interval ? served : 0;
        // Cross a turn only if it starts on a whole slice and there
        // is no competing output. Recheck after every short write.
        const bool solo = !spent && first == slice && queued() == 1;
        const auto turn = solo ? detail::solo_data_size : detail::fair_interval - spent;
        if (slots < 2 || !item.continuations || turn <= first || room <= offer.chunks[0].size() + first)
        {
            return 0;
        }
        // A short final slice can fit even when a full slice would cross the turn.
        auto extra = std::min(slots - 1, std::size_t{item.continuations});
        if (item.body.size() > turn)
        {
            extra = std::min(extra, (turn - first) / slice);
        }
        room -= offer.chunks[0].size();
        auto count = std::min(first + extra * slice, item.body.size());
        if (room < count)
        {
            // A hard credit limit clips the last slice in either case. Offer
            // that prefix now and resume at its exact offset. For the shared
            // queue, preserve the recheck before starting another slice.
            count = static_cast<std::size_t>(room);
            if (!credit_limited)
            {
                count -= (count - first) % slice;
            }
        }
        offer.chunks[1] = item.body.substr(0, count);
        offer.fin = count == item.body.size();
        return (count - first + slice - 1) / slice;
    }

    void advance(stream_id id, std::size_t count)
    {
        if (auto* bytes = control_buffer(id))
        {
            if (id == local[1])
            {
                compression.advance_encoder(count);
            }
            bytes->erase(0, count);
            return;
        }
        auto* front = front_stream(id);
        auto& stream = front ? *front : streams.at(id);
        auto& item = stream.output;
        const auto framing = std::min(count, item.framing.bytes().size() - item.offset);
        item.offset += framing;
        if (item.offset == item.framing.bytes().size())
        {
            item.framing.clear();
            item.offset = 0;
        }
        const auto body = count - framing;
        if (body > item.body_slice_remaining)
        {
            // A short transport write may end inside a joined slice. Keep
            // only its unsent suffix active, including a short final slice.
            constexpr auto slice = detail::data_chunk_size;
            const auto extra = 1 + (body - item.body_slice_remaining - 1) / slice;
            item.continuations = static_cast<std::uint8_t>(item.continuations - extra);
            item.body_slice_remaining = std::min(item.body.size(), item.body_slice_remaining + extra * slice);
        }
        item.body.remove_prefix(body);
        item.body_slice_remaining -= body;
        if (body)
        {
            charge_body(id, stream, body);
            if (item.notify)
            {
                events_.on_output_consumed(id, body);
            }
        }
    }

private:
    Handler& events_;

    void control(std::uint64_t type, std::string_view payload)
    {
        if (type == detail::settings_frame)
        {
            settings(payload);
        }
        else if (type == detail::priority_request || type == detail::priority_push)
        {
            priority(type, payload);
        }
        else
        {
            const auto id = detail::identifier(payload);
            if (!payload.empty())
            {
                throw connection_error(frame_error, "HTTP/3 trailing control frame bytes");
            }
            if (type == detail::goaway_frame)
            {
                if ((!server && (id & 3) != 0) || (peer_goaway && id > *peer_goaway))
                {
                    throw connection_error(id_error, "HTTP/3 invalid GOAWAY identifier");
                }
                peer_goaway = id;
                events_.on_goaway(static_cast<stream_id>(id));
            }
            else if (type == detail::max_push_id)
            {
                if (!server)
                {
                    throw connection_error(frame_unexpected, "HTTP/3 MAX_PUSH_ID from server");
                }
                if (push_limit && id < *push_limit)
                {
                    throw connection_error(id_error, "HTTP/3 decreasing MAX_PUSH_ID");
                }
                push_limit = id;
            }
            else
            {
                if (!server)
                {
                    throw connection_error(id_error, "HTTP/3 CANCEL_PUSH for unpermitted push");
                }
                throw connection_error(id_error, "HTTP/3 CANCEL_PUSH for unknown push");
            }
        }
    }

    void decode_fields(
        stream_id id,
        detail::input_stream& stream,
        std::string_view block,
        qpack::prefix prefix,
        bool ends_stream
    )
    {
        try
        {
            if constexpr (request_handler<Handler>)
            {
                if (server && !stream.got_head)
                {
                    decoded_request head;
                    read_request(block, prefix, head);
                    compression.acknowledge(static_cast<std::uint64_t>(id), prefix.required, decoder_output);
                    check_control_output();
                    if (!stream.priority_update)
                    {
                        for (const auto& field : head.unchecked())
                        {
                            if (field.name == "priority")
                            {
                                set_priority(id, stream, http::parse_priority(field.value));
                            }
                        }
                    }
                    head.ends_stream = ends_stream;
                    events_.on_request(id, head);
                    stream.got_head = true;
                    return;
                }
            }
            auto fields = compression.decode(block, prefix, bounds.max_header_bytes, bounds.max_header_fields);
            compression.acknowledge(static_cast<std::uint64_t>(id), prefix.required, decoder_output);
            check_control_output();
            bool informational = false;
            if (!stream.got_head)
            {
                const std::string_view name = server ? "priority" : ":status";
                for (const auto& field : fields)
                {
                    if (field.name == name)
                    {
                        if (server && !stream.priority_update)
                        {
                            set_priority(id, stream, http::parse_priority(field.value));
                        }
                        informational = !server && field.value.starts_with('1');
                    }
                }
            }
            events_.on_headers(id, std::move(fields), stream.got_head);
            stream.got_trailers = stream.got_head;
            stream.got_head = !informational;
        }
        catch (const qpack::error& error)
        {
            if (error.code == qpack::error_code::field_limit)
            {
                throw stream_error{excessive_load};
            }
            throw;
        }
    }

    void reject(stream_id id, detail::input_stream& stream, std::uint64_t code)
    {
        stream.rejected = true;
        events_.on_reset(id, code);
    }

    void unblock_fields()
    {
        if (!blocked_count)
        {
            return;
        }
        for (auto& [id, record] : streams)
        {
            auto& stream = record.input;
            if (!stream.blocked_prefix || stream.blocked_prefix->required > compression.insert_count())
            {
                continue;
            }
            const auto count = stream.payload.size() + stream.after_blocked.size();
            blocked_bytes -= count;
            --blocked_count;
            const auto prefix = *stream.blocked_prefix;
            stream.blocked_prefix.reset();
            auto payload = std::move(stream.payload);
            stream.payload.clear();
            auto rest = std::move(stream.after_blocked);
            stream.after_blocked.clear();
            try
            {
                decode_fields(id, stream, payload, prefix, stream.fin_while_blocked && rest.empty());
                events_.on_credit(id, read_frames(id, stream, rest, stream.fin_while_blocked));
            }
            catch (const stream_error& error)
            {
                reject(id, stream, error.code);
            }
        }
    }

    std::size_t instructions(detail::input_stream& stream, std::string_view bytes, bool fin)
    {
        const bool encoder = stream.type == detail::encoder_stream;
        const auto code = encoder ? qpack::error_code::encoder_stream : qpack::error_code::decoder_stream;
        if (fin)
        {
            throw connection_error(closed_critical_stream, "HTTP/3 closed QPACK stream");
        }
        // The previous fragment has already been credited. Keep only the incomplete instruction.
        const auto size = bytes.size();
        if (stream.partial.empty())
        {
            while (encoder ? compression.read_encoder(bytes) : compression.read_decoder(bytes))
            {
                if (encoder)
                {
                    unblock_fields();
                }
            }
            stream.partial.assign(bytes);
        }
        else
        {
            stream.partial.append(bytes);
            auto remaining = std::string_view(stream.partial);
            while (encoder ? compression.read_encoder(remaining) : compression.read_decoder(remaining))
            {
                if (encoder)
                {
                    unblock_fields();
                }
            }
            stream.partial.erase(0, stream.partial.size() - remaining.size());
        }
        if (stream.partial.size() > bounds.max_control_bytes)
        {
            throw qpack::error(code);
        }
        if (encoder)
        {
            compression.report_inserts(decoder_output);
            check_control_output();
        }
        return size;
    }

    std::size_t read_frames(stream_id id, detail::input_stream& stream, std::string_view bytes, bool fin)
    {
        using namespace detail;
        const auto size = bytes.size();
        std::size_t withheld = 0;
        while (!bytes.empty())
        {
            if (!stream.frame)
            {
                frame_header frame;
                if (!parse_header(bytes, stream.partial, frame, read_frame_header, 16))
                {
                    break;
                }
                if (stream.type != control_stream && webtransport_local)
                {
                    // On a bidirectional stream the signal value and the session ID take the place of a frame
                    // header; only the stream's initiator may send it, and only first (draft 17 section 4.3).
                    const bool peer_initiated = ((id & 1) == 0) == server;
                    if (frame.type == webtransport_wire::stream_signal)
                    {
                        if (!peer_initiated || stream.framed)
                        {
                            throw connection_error(frame_unexpected, "HTTP/3 misplaced WebTransport stream signal");
                        }
                        return webtransport_stream(id, stream, frame.length, bytes, fin, size);
                    }
                    if (!server && peer_initiated)
                    {
                        throw connection_error(stream_creation_error, "HTTP/3 server opened a bidirectional stream");
                    }
                }
                stream.framed = true;
                start_frame(stream, frame);
                stream.frame = frame;
            }
            auto& frame = *stream.frame;
            const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(frame.length, bytes.size()));
            const auto part = bytes.substr(0, length);
            const bool on_control = stream.type == control_stream;
            const bool collect = on_control ? frame.type == settings_frame || frame.type == goaway_frame
                                                  || frame.type == cancel_push || frame.type == max_push_id
                                                  || frame.type == priority_request || frame.type == priority_push
                                            : frame.type == headers_frame;
            auto payload = part;
            if (!on_control && frame.type == data_frame && length)
            {
                withheld += length - events_.on_data(id, part);
            }
            else if (collect && (frame.length != length || !stream.payload.empty()))
            {
                stream.payload.append(part);
                payload = stream.payload;
            }
            bytes.remove_prefix(length);
            frame.length -= length;
            if (frame.length)
            {
                break;
            }

            const auto type = frame.type;
            stream.frame.reset();
            if (collect)
            {
                if (on_control)
                {
                    control(type, payload);
                }
                else
                {
                    auto block = payload;
                    const auto prefix = compression.read_prefix(block);
                    if (prefix.required > compression.insert_count())
                    {
                        // The field section is bounded and consumed into QPACK's blocked budget.
                        // Only bytes after this field section still need QUIC credit.
                        withheld += block_field(stream, prefix, block, bytes, fin);
                        return size - withheld;
                    }
                    decode_fields(id, stream, block, prefix, fin && bytes.empty());
                }
                stream.payload.clear();
            }
        }
        if (fin)
        {
            if (stream.frame || !stream.partial.empty())
            {
                throw connection_error(frame_error, "HTTP/3 truncated frame");
            }
            if (stream.type == control_stream)
            {
                throw connection_error(closed_critical_stream, "HTTP/3 closed control stream");
            }
            if (!stream.got_head)
            {
                throw stream_error{request_incomplete};
            }
            events_.on_end_stream(id);
        }
        return size - withheld;
    }

    std::size_t read_stream(stream_id id, std::string_view bytes, bool fin)
    {
        using namespace detail;
        auto& record = streams[id];
        auto& stream = record.receive();
        const auto size = bytes.size();
        if (stream.rejected)
        {
            return size;
        }
        if ((id & 2) != 0)
        {
            if (!stream.type)
            {
                std::uint64_t type = 0;
                if (!parse_header(bytes, stream.partial, type, read_varint, 8))
                {
                    return size;
                }
                stream.type = type;
                if (type == push_stream)
                {
                    throw connection_error(server ? stream_creation_error : id_error, "HTTP/3 unpermitted push stream");
                }
                if (type == control_stream || type == encoder_stream || type == decoder_stream)
                {
                    auto& previous = peer[type == control_stream ? 0 : static_cast<std::size_t>(type - 1)];
                    if (previous >= 0)
                    {
                        throw connection_error(stream_creation_error, "HTTP/3 duplicate critical stream");
                    }
                    previous = id;
                }
            }
            if (*stream.type == webtransport_wire::uni_stream_type && webtransport_local)
            {
                std::uint64_t session = 0;
                if (!parse_header(bytes, stream.partial, session, read_varint, 8))
                {
                    // A stream that ends before its session ID carries nothing.
                    return size;
                }
                return webtransport_stream(id, stream, session, bytes, fin, size);
            }
            const auto consumed = size - bytes.size();
            if (*stream.type >= encoder_stream)
            {
                return *stream.type <= decoder_stream ? consumed + instructions(stream, bytes, fin) : size;
            }
            return consumed + read_frames(id, stream, bytes, fin);
        }
        if (!server && !record.has_output && !webtransport_local)
        {
            throw connection_error(stream_creation_error, "HTTP/3 unexpected bidirectional stream");
        }
        if (auto saved = priorities.extract(id))
        {
            set_priority(id, stream, saved.mapped());
            stream.priority_update = true;
        }
        try
        {
            return read_frames(id, stream, bytes, fin);
        }
        catch (const stream_error& error)
        {
            reject(id, stream, error.code);
            return 0; // Reset discards and releases outstanding credit for this stream.
        }
    }

    // Hands a WebTransport stream to the handler; the engine credits every byte read so far and ignores the rest.
    std::size_t webtransport_stream(
        stream_id id,
        detail::input_stream& stream,
        std::uint64_t session,
        std::string_view rest,
        bool fin,
        std::size_t size
    )
    {
        // A session ID names the client-initiated bidirectional stream of the CONNECT (draft 17 section 4.5).
        if ((session & 3) != 0)
        {
            throw connection_error(id_error, "HTTP/3 invalid WebTransport session ID");
        }
        stream.rejected = true;
        if constexpr (webtransport_handler<Handler>)
        {
            events_.on_webtransport_stream(id, session, rest, fin);
        }
        return size;
    }

    void prepare_body(stream_id id, detail::output_stream& item)
    {
        const auto chunk = events_.provide(id);
        if (chunk.bytes.empty() && !chunk.fin)
        {
            item.deferred = true;
            return;
        }
        item.body = chunk.bytes;
        item.backing = chunk.backing;
        item.notify = chunk.notify_consumed;
        item.large_frames = chunk.large_frames;
        item.trailers = chunk.trailers;
        item.needs_body = !chunk.fin;
        item.fin = chunk.fin && !item.trailers;
    }
};
} // namespace pace::http3::wire
