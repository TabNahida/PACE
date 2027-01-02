#pragma once

#include <pace/http2/protocol.hpp>
#include <pace/runtime/ascii.hpp>
#include "http/delivery.hpp"
#include "http/multiplex_fields.hpp"
#include "http/priority.hpp"
#include "http/request_cache.hpp"
#include "http2/frame.hpp"
#include "http2/hpack.hpp"
#include "runtime/reactor_allocator.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <deque>
#include <exception>
#include <iterator>
#include <list>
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
#include <vector>

namespace pace::http
{
struct stream_exchange;
struct pool_request;
} // namespace pace::http

namespace pace::http2
{
struct stream_state
{
    struct client_state
    {
        http::response response{.content_type = {}};
        http::header_map pending_head;
        std::shared_ptr<http::pool_request> job;
        std::size_t result_index = 0, informational = 0, upload_offset = 0;
    };

private:
    // Each endpoint receives only one kind of message. The wire stream
    // already tracks the submitted method for HEAD and CONNECT responses.
    using inbound = std::variant<http::request, client_state>;
    inbound message_;

public:
    explicit stream_state(bool server)
        : message_(server ? inbound{std::in_place_type<http::request>} : inbound{std::in_place_type<client_state>})
    {
    }

    http::request& request()
    {
        return std::get<http::request>(message_);
    }

    client_state& client()
    {
        return std::get<client_state>(message_);
    }

    http::response& response()
    {
        return client().response;
    }

    std::shared_ptr<http::stream_exchange> flow;
    std::string outgoing;

    // Keep per-stream storage small for complete requests and buffered
    // responses. Flow-control stalls, streaming budgets and trailers
    // share a lazily allocated reactor node when needed.
    struct stream_extension
    {
        http::header_map trailers;
        // The send timeout: when the stream was first seen waiting for flow-control credit, and the DATA sent by then.
        std::chrono::steady_clock::time_point stalled{};
        std::uint64_t stalled_service = 0;
        std::size_t header_bytes = 0, header_fields = 0;

        void charge(const http::header_map& fields)
        {
            header_bytes = 0;
            header_fields = fields.size();
            for (const auto& field : fields)
            {
                header_bytes += field.name.size() + field.value.size() + 32;
            }
        }

        limits trailer_limits(limits remaining) const
        {
            remaining.max_header_bytes -= header_bytes;
            remaining.max_header_fields -= header_fields;
            return remaining;
        }

        static void* operator new(std::size_t size)
        {
            return pace::detail::promise_base::operator new(size);
        }

        static void operator delete(void* memory, std::size_t size) noexcept
        {
            pace::detail::promise_base::operator delete(memory, size);
        }
    };

    std::unique_ptr<stream_extension> extra;

    stream_extension& extension()
    {
        if (!extra)
        {
            extra = std::make_unique<stream_extension>();
        }
        return *extra;
    }

    std::size_t header_bytes = 0, header_fields = 0;
    std::chrono::steady_clock::time_point opened{};
    std::size_t buffered = 0;
    std::uint16_t authority_default_port = 0;
    bool counted = false;
    bool incoming_complete = false, trailer_block = false, replied = false, resetting = false;
    bool final_status : 1 = false;
    bool site_host : 1 = false;
    // Only after taking ownership of the retired request's trailer slot.
    bool reply_trailers : 1 = false;
};
} // namespace pace::http2

namespace pace::http2::wire
{
inline constexpr std::uint8_t data = 0;
inline constexpr std::uint8_t headers = 1;
inline constexpr std::uint8_t priority = 2;
inline constexpr std::uint8_t rst_stream = 3;
inline constexpr std::uint8_t settings = 4;
inline constexpr std::uint8_t push_promise = 5;
inline constexpr std::uint8_t ping = 6;
inline constexpr std::uint8_t goaway = 7;
inline constexpr std::uint8_t window_update = 8;
inline constexpr std::uint8_t continuation = 9;
inline constexpr std::uint8_t priority_update = 16;

inline constexpr std::uint8_t flag_none = 0;
inline constexpr std::uint8_t flag_end_stream = 1;
inline constexpr std::uint8_t flag_ack = 1;
inline constexpr std::uint8_t flag_end_headers = 4;
inline constexpr std::uint8_t flag_padded = 8;
inline constexpr std::uint8_t flag_priority = 32;

// The RFC 9113 error codes that RST_STREAM and GOAWAY carry.
inline constexpr std::uint32_t no_error = 0;
inline constexpr std::uint32_t protocol_error = 1;
inline constexpr std::uint32_t internal_error = 2;
inline constexpr std::uint32_t flow_control_error = 3;
inline constexpr std::uint32_t settings_timeout = 4;
inline constexpr std::uint32_t stream_closed = 5;
inline constexpr std::uint32_t frame_size_error = 6;
inline constexpr std::uint32_t refused_stream = 7;
inline constexpr std::uint32_t cancel = 8;
inline constexpr std::uint32_t compression_error = 9;
inline constexpr std::uint32_t connect_error = 10;
inline constexpr std::uint32_t enhance_your_calm = 11;

inline constexpr std::uint16_t settings_header_table_size = 1;
inline constexpr std::uint16_t settings_enable_push = 2;
inline constexpr std::uint16_t settings_max_concurrent_streams = 3;
inline constexpr std::uint16_t settings_initial_window_size = 4;
inline constexpr std::uint16_t settings_max_frame_size = 5;
inline constexpr std::uint16_t settings_max_header_list_size = 6;
inline constexpr std::uint16_t settings_enable_connect_protocol = 8;
inline constexpr std::uint16_t settings_no_rfc7540_priorities = 9;

struct setting
{
    std::uint16_t id;
    std::uint32_t value;
};

// A received field section opens a peer's request stream, or it is another kind: a response, an informational
// response or trailers.
enum class block_kind : std::uint8_t
{
    request,
    headers
};

// The body of a stream. The engine sends `buffered` first; its owner keeps those bytes alive until the stream closes.
// With `provided`, the handler's provide() supplies the rest.
struct body_source
{
    std::string_view buffered{};
    bool provided = false;

    bool has_body() const noexcept
    {
        return provided || !buffered.empty();
    }
};

enum class body_status : std::uint8_t
{
    // More bytes follow.
    more,
    // Nothing now; resume_data() schedules the stream again.
    deferred,
    // Send these bytes and wait for resume_data() before choosing this stream again.
    pause,
    // The bytes end the stream.
    end,
    // The bytes end the body; the outbound trailers end the stream.
    trailers
};

// The provider owns the bytes through synchronous framing. Only a provider
// guaranteeing the longer lifetime through the initial nonblocking write
// may let the TCP driver gather its view.
struct body_chunk
{
    std::string_view bytes{};
    body_status status = body_status::more;
    bool borrow_through_write = false;
};

inline constexpr std::int32_t initial_window = 65535;
inline constexpr std::uint32_t default_frame_size = 16384;
inline constexpr std::size_t write_budget = std::size_t{64} * 1024;
// A bulk handoff can fill eight TLS 1.3 records. Allow 32 bytes per
// record for its 22 bytes of framing and allocation headroom, so sealing
// a full batch does not cross the 128 KiB allocation boundary.
inline constexpr std::size_t bulk_write_budget = 2 * write_budget - (2 * write_budget / default_frame_size) * 32;
// Account for each DATA header in one gathered write. The provider caps frames at default_frame_size even
// when the peer allows larger frames. Smaller flow-control windows can still split the payload.
inline constexpr std::size_t preferred_payload =
    write_budget - ((write_budget + default_frame_size - 1) / default_frame_size) * frame_header_size;

struct receive_credit
{
    std::int64_t available = initial_window;
    std::size_t consumed = 0;

    bool debit(std::size_t count)
    {
        available -= static_cast<std::int64_t>(count);
        return count == 0 || available >= 0;
    }

    std::uint32_t credit(std::size_t count)
    {
        consumed += count;
        if (consumed >= default_frame_size || (available <= 0 && consumed != 0))
        {
            available += static_cast<std::int64_t>(consumed);
            return static_cast<std::uint32_t>(std::exchange(consumed, 0));
        }
        return 0;
    }
};

struct stream : stream_state
{
    http::detail::request_delivery delivery;
    std::int64_t send_window;
    receive_credit receive_window;
    // Keep the source view and its flag separate so that the node fits
    // the smaller reactor size class even with an active upload timer.
    std::string_view buffered_body;
    std::shared_ptr<const std::string> split_body;
    std::optional<std::uint64_t> content_length;
    std::uint64_t received_bytes = 0, last_service = 0;
    http::priority_parameters priority;
    bool priority_overridden = false;
    bool local_closed = false;
    bool remote_closed = false;
    bool received_head = false;
    bool merge_cookies = false;
    bool provided = false;
    bool deferred = false;
    bool data_finished = false;
    bool head_request = false;
    bool connect_request = false;
    bool no_response_body = false;
    // last_service still marks the connection DATA offset when this stream opened.
    bool service_at_open = true;
    // Linked only while waiting for a server handler. Wire retirement
    // unlinks the stream before its node leaves the table.
    std::int32_t ready_id = 0;
    stream* ready_prev = nullptr;
    stream* ready_next = nullptr;

    stream(std::int64_t send, std::uint32_t receive, bool server)
        : stream_state(server)
        , send_window(send)
        , receive_window{.available = receive}
    {
    }

    void set_body(body_source body) noexcept
    {
        buffered_body = body.buffered;
        provided = body.provided;
    }

    bool has_body() const noexcept
    {
        return provided || !buffered_body.empty();
    }

    bool has_trailers() const noexcept
    {
        return reply_trailers || (extra && !extra->trailers.empty());
    }

    http::header_map& outgoing_trailers()
    {
        return reply_trailers ? request().trailers : extension().trailers;
    }

    void resume_data() noexcept
    {
        deferred = false;
    }

    void mark_data_finished() noexcept
    {
        data_finished = true;
    }
};

// Stream IDs arrive in strictly increasing order. The list owns the streams
// and keeps iterators stable during callbacks. Most server batches append at
// one end and retire at the other. Index a batch only on a middle lookup.
class stream_table
{
    using entry = std::pair<const std::int32_t, stream>;
    using storage = std::list<entry, reactor_allocator<entry>>;

public:
    using iterator = storage::iterator;

    stream_table() = default;
    ~stream_table() = default;
    stream_table(const stream_table&) = delete;
    stream_table& operator=(const stream_table&) = delete;
    stream_table(stream_table&&) = delete;
    stream_table& operator=(stream_table&&) = delete;

    auto begin() noexcept
    {
        return rows_.begin();
    }

    auto end() noexcept
    {
        return rows_.end();
    }

    auto begin() const noexcept
    {
        return rows_.begin();
    }

    auto end() const noexcept
    {
        return rows_.end();
    }

    bool empty() const noexcept
    {
        return rows_.empty();
    }

    std::size_t size() const noexcept
    {
        return rows_.size();
    }

    stream& append(std::int32_t id, std::int64_t send, std::uint32_t receive, bool server)
    {
        if (!slots_.empty())
        {
            // A stalled stream can outlive many short ones. Retain a bounded
            // number of holes, independent of the largest peer stream ID.
            if (slots_.size() >= 2 * size() + 16)
            {
                slots_.clear();
            }
            if (slots_.size() == slots_.capacity())
            {
                slots_.reserve(2 * slots_.size());
            }
        }
        auto pos = rows_.emplace(
            end(),
            std::piecewise_construct,
            std::forward_as_tuple(id),
            std::forward_as_tuple(send, receive, server)
        );
        if (!slots_.empty())
        {
            slots_.push_back({id, true, pos});
        }
        return pos->second;
    }

    iterator find(std::int32_t id)
    {
        if (empty() || id < rows_.front().first || id > rows_.back().first)
        {
            return end();
        }
        if (id == rows_.front().first)
        {
            cursor_.reset();
            return begin();
        }
        if (id == rows_.back().first)
        {
            auto pos = std::prev(end());
            if (slots_.empty())
            {
                cursor_ = pos;
            }
            return pos;
        }
        if (slots_.empty())
        {
            if (size() == 2)
            {
                return end();
            }
            // Sequential reads in either direction need no index. Because
            // the ID is strictly between the endpoints, this step stays in range.
            auto adjacent = cursor_.value_or(begin());
            if (adjacent->first < id)
            {
                ++adjacent;
            }
            else if (adjacent->first > id)
            {
                --adjacent;
            }
            if (adjacent->first == id)
            {
                cursor_ = adjacent;
                return adjacent;
            }
            cursor_.reset();
            slots_.reserve(size());
            for (auto pos = begin(); pos != end(); ++pos)
            {
                slots_.push_back({pos->first, true, pos});
            }
        }
        auto it = locate(id);
        if (it == slots_.end() || it->id != id || !it->live)
        {
            return end();
        }
        recent_ = static_cast<std::size_t>(it - slots_.begin());
        return it->pos;
    }

    bool contains(std::int32_t id)
    {
        return find(id) != end();
    }

    stream& at(std::int32_t id)
    {
        auto pos = find(id);
        if (pos == end())
        {
            throw std::out_of_range("unknown HTTP/2 stream");
        }
        return pos->second;
    }

    void erase(iterator pos)
    {
        if (!slots_.empty())
        {
            if (size() <= 3)
            {
                slots_.clear();
            }
            else
            {
                const auto id = pos->first;
                auto& s = recent_ < slots_.size() && slots_[recent_].id == id ? slots_[recent_] : *locate(id);
                s.live = false;
                s.pos = {};
            }
        }
        else if (cursor_ && *cursor_ == pos)
        {
            cursor_.reset();
        }
        rows_.erase(pos);
    }

    // Every remaining node belongs to a verified complete turn. No
    // lookup can occur during a nonthrowing, application-private release.
    template <class Release>
    void retire_all(Release release) noexcept
    {
        cursor_.reset();
        slots_.clear();
        while (!rows_.empty())
        {
            release(rows_.front().second);
            rows_.pop_front();
        }
    }

    void trim_idle()
    {
        if (empty() && slots_.capacity() > default_frame_size / sizeof(slot))
        {
            std::vector<slot>{}.swap(slots_);
        }
    }

private:
    struct slot
    {
        std::int32_t id;
        bool live;
        iterator pos;
    };

    storage rows_;
    std::optional<iterator> cursor_;
    std::vector<slot> slots_;
    // A hint across erases and rebuilds. Check bounds and ID before using it.
    std::size_t recent_ = 0;

    std::vector<slot>::iterator locate(std::int32_t id)
    {
        // New streams often occupy adjacent odd IDs even with an old
        // stream still open. Check the key before using either hint.
        const auto distance = static_cast<std::size_t>(slots_.back().id - id) / 2;
        if (distance < slots_.size() && slots_[slots_.size() - distance - 1].id == id)
        {
            return slots_.end() - static_cast<std::ptrdiff_t>(distance + 1);
        }
        if (recent_ + 1 < slots_.size() && slots_[recent_ + 1].id == id)
        {
            return slots_.begin() + static_cast<std::ptrdiff_t>(recent_ + 1);
        }
        return std::ranges::lower_bound(slots_, id, {}, &slot::id);
    }
};

// The events of one connection, which the engine calls directly. A throw fails the connection with INTERNAL_ERROR, and
// engine::handler_failure() keeps the exception for the owner.
template <class Handler>
concept engine_handler = requires(
    Handler& handler,
    std::int32_t id,
    stream& state,
    block_kind kind,
    http::header_map& fields,
    std::size_t size,
    std::string_view bytes,
    bool flag,
    std::uint32_t code
) {
    // A field section starts. It has been decoded and validated within the configured limits.
    handler.on_headers_begin(id, state, kind, flag);
    // Its fields, which the handler may move from, and their RFC 9113 list size.
    handler.on_fields(id, state, fields, size);
    // The section ends; `flag` is END_STREAM.
    handler.on_headers_end(id, state, kind, flag);
    // DATA payload without padding. The handler returns its flow-control credit with consume_connection() and
    // consume_stream().
    handler.on_data(id, state, bytes);
    // A DATA frame ended the stream.
    handler.on_end_stream(id, state);
    // A SETTINGS frame, or with `flag` its acknowledgment.
    handler.on_settings(flag);
    // A GOAWAY frame and its error code.
    handler.on_goaway(code);
    // A peer's RST_STREAM, before the stream closes.
    handler.on_peer_reset(id);
    // The stream leaves the engine with this error code. The handler may move its stream_state part out.
    handler.on_close(id, state, code);
    // Up to `size` bytes from a stream whose body_source is `provided`.
    { handler.provide(id, state, size) } -> std::same_as<body_chunk>;
};

// A handler that also takes borrowed request fields. The engine then decodes an initial request without copying its
// fields, and replays a request whose compressed block repeats the previous one without decoding it again.
template <class Handler>
concept replaying_handler =
    requires(Handler& handler, std::int32_t id, stream& state, std::span<indexed_field>& fields, std::size_t size) {
        handler.on_fields(id, state, fields, size);
    };

// A body follows the prefix ending at header_end in bytes. Offsets survive reallocations and partial writes.
struct output_batch
{
    struct body
    {
        std::size_t header_end = 0;
        std::size_t wire_end = 0;
        std::string payload;
        // One reference, on the last slice of each run, pins all its
        // immutable views. finish_borrow consumes them in wire order.
        std::shared_ptr<const std::string> owner{};
        const char* borrowed = nullptr;
        const char* pinned = nullptr;
        std::size_t length = 0;

        std::string_view bytes() const
        {
            if (borrowed)
            {
                return {borrowed, length};
            }
            return pinned ? std::string_view(pinned, length) : std::string_view(payload);
        }
    };

    std::string bytes;
    std::vector<body> bodies;
    std::size_t payload_bytes = 0;
    std::size_t retained_capacity = 0;
    // Only the gathered TLS server writer can seal a larger batch inline.
    std::size_t inline_limit = 0;
    std::size_t write_limit = write_budget;
    bool fit_data_to_write = false;
    bool synchronous_write = false;

    // Before yielding, own any borrowed frames still needed for a retry. Keep the
    // original wire offsets, including when a short write stopped inside a frame.
    bool finish_borrow(std::size_t sent)
    {
        bool borrowed = false;
        for (auto& part : bodies)
        {
            if (part.borrowed)
            {
                borrowed = true;
                if (part.wire_end > sent)
                {
                    const auto left = std::min(part.length, part.wire_end - sent);
                    part.payload.assign(part.borrowed + (part.length - left), left);
                }
                part.borrowed = nullptr;
                part.owner.reset();
            }
        }
        return borrowed;
    }

    std::size_t size() const noexcept
    {
        return bytes.size() + payload_bytes;
    }

    // A separate DATA slice splits the surrounding frame bytes. In a full
    // TLS record keep room for an incoming tail, a header, one short body,
    // another header and the next large body. A slice reaching the end of
    // this record can itself occupy that last position. Earlier records do
    // not count, so only the last two gathered slices need inspection.
    bool fits_record(std::size_t start, std::size_t size) const noexcept
    {
        const auto offset = start % default_frame_size;
        const std::size_t slots = offset + size >= default_frame_size ? 2 : 1;
        if (bodies.size() < slots)
        {
            return true;
        }
        const auto& prior = bodies[bodies.size() - slots];
        return prior.wire_end - prior.length <= start - offset;
    }

    std::size_t buffers(std::size_t offset, std::span<std::string_view> parts) const;

    struct prefix
    {
        std::span<const std::string_view> parts;
        std::size_t size;
    };

    // Build one TLS submission. When all parts fit its limits, the
    // remaining wire size is already known. Do not walk the views again.
    prefix write_prefix(std::size_t offset, std::span<std::string_view> storage) const
    {
        if (storage.empty() || offset >= size() || !write_limit)
        {
            return {};
        }
        if (bodies.empty())
        {
            storage.front() = std::string_view(bytes).substr(offset, write_limit);
            return {storage.first(1), storage.front().size()};
        }
        const auto count = buffers(offset, storage);
        const auto remaining = size() - offset;
        if (count < storage.size() && remaining <= write_limit)
        {
            return {storage.first(count), remaining};
        }
        std::size_t used = 0;
        std::size_t length = 0;
        while (used < count && length < write_limit)
        {
            auto& part = storage[used++];
            part = part.substr(0, write_limit - length);
            length += part.size();
        }
        return {storage.first(used), length};
    }
};

namespace detail
{
struct rate
{
    std::chrono::steady_clock::time_point since{};
    std::size_t count = 0;

    bool accept(std::chrono::steady_clock::time_point now, std::chrono::milliseconds window, std::size_t maximum)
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

struct field_section
{
    frame_header head;
    block_kind kind = block_kind::headers;
    std::uint32_t stream_error = no_error;
};

struct partial_section
{
    field_section start;
    std::string block;
    std::size_t count = 1;
};

inline bool has_flag(const frame_header& head, std::uint8_t flag)
{
    return (head.flags & flag) != 0;
}

// The state of one connection, and the parts of the protocol that raise no handler event.
struct engine_state
{
    using clock = std::chrono::steady_clock;
    static constexpr std::int64_t max_window = stream_id_mask;
    static constexpr std::uint32_t max_frame_size = 0xff'ffff;
    static constexpr std::uint64_t service_interval = std::uint64_t{64} * 1024;
    static constexpr std::size_t batch_size = write_budget;
    static constexpr std::size_t inline_body_limit = 64;

    bool server;
    limits bounds;
    hpack encoder;
    hpack decoder;
    stream_table streams;
    std::map<std::int32_t, http::priority_parameters> idle_priorities;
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
    std::uint64_t data_bytes = 0, last_fair_service = 0;
    // Set by choose_data: a stream has body data ready and no flow-control credit to send it.
    bool starved = false;
    std::uint32_t initial_receive_window = initial_window;
    std::uint32_t advertised_receive_window = initial_window;
    bool output_overflow = false;
    std::uint32_t error = no_error;
    bool peer_goaway = false, local_goaway = false, failed = false, first_frame = true;
    bool receiving = false;
    bool peer_connect = false, prioritized = false, received_data_since_probe = false;
    std::optional<bool> peer_no_priorities;
    rate reset_rate, settings_rate, ping_rate, all_pings, empty_rate;
    std::uint64_t ping_progress = 0;
    clock::time_point now = clock::now();
    std::optional<clock::time_point> settings_sent;
    std::optional<partial_section> section;
    // The last exception a handler event threw.
    std::exception_ptr handler_error;

    // Only an initial request decoded without mutating HPACK can be replayed. Any full decode or
    // change of decoder limits invalidates these borrowed table entries before they can be used again.
    struct previous_head
    {
        hpack_field_block fields;
        std::string block;
        std::optional<std::uint64_t> content_length;
        http::priority_parameters priority;
        bool end_stream = false, head_request = false, connect_request = false, merge_cookies = false;
        bool site_host = false;
    } previous;

    std::string queued, input;
    std::size_t gathered_bytes = 0;

    engine_state(bool is_server, const limits& value)
        : server(is_server)
        , bounds(value)
        , preface_bytes(is_server ? 0 : client_preface.size())
        , queued(is_server ? std::string{} : std::string(client_preface))
    {
        encoder.encoder_limit(std::min<std::size_t>(4096, bounds.max_dynamic_table_bytes));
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

    std::atomic<std::uint64_t>* parse_errors = nullptr;

    void note_error(std::uint32_t code) const noexcept
    {
        if (parse_errors
            && (code == protocol_error || code == frame_size_error || code == compression_error
                || code == flow_control_error || code == stream_closed || code == enhance_your_calm))
        {
            parse_errors->fetch_add(1, std::memory_order_relaxed);
        }
    }

    void fail(std::uint32_t code)
    {
        if (!failed)
        {
            note_error(code);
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

    // Client and peer streams arrive in ascending ID order. Build each
    // state once with the current flow-control windows, directly in its node.
    stream& open_stream(std::int32_t id)
    {
        auto& item = streams.append(id, peer_initial_window, initial_receive_window, server);
        item.last_service = data_bytes;
        return item;
    }

    bool idle(std::int32_t id) const
    {
        return id % 2 == 0 || id > (server ? last_peer_stream : last_local_stream);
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

    bool allow_ping(bool ack)
    {
        // grpc-go probes after full frames and after short request/reply exchanges.
        // Consume both directions together. Neither bytes nor exchanges bank a burst.
        const auto idle_limit = bounds.max_pings_per_window;
        const auto ceiling = idle_limit ? std::max(idle_limit, bounds.max_active_pings_per_window) : 0;
        if (!allow(all_pings, ceiling))
        {
            return false;
        }
        const auto sent = data_bytes - ping_progress;
        if (!ack && (sent >= 16'384 || (sent != 0 && received_data_since_probe)))
        {
            ping_progress = data_bytes;
            received_data_since_probe = false;
            return true;
        }
        return allow(ping_rate, idle_limit);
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

    // The borrowed block supplies one classification for each view. The
    // owning decoder passes ordinary strings and classifies them here.
    template <std::size_t capacity = 0>
    bool validate_fields(
        const auto& fields,
        stream& state,
        bool end_stream,
        const std::array<std::uint8_t, capacity>& kinds = {}
    )
    {
        using namespace http::multiplex_fields;
        bool regular = false;
        bool saw_cookie = false;
        bool checked_authority = false;
        std::string_view host;
        std::array<std::string_view, hpack_name::pseudo.size()> values{};
        std::size_t position = 0;
        std::uint32_t pseudo = 0;
        std::optional<std::uint64_t> length;
        std::optional<http::priority_parameters> requested_priority;
        for (const auto& field : fields)
        {
            const auto& name = field.name;
            const auto& value = field.value;
            // The method, scheme, protocol, status and path each have
            // stricter grammars below, including the asterisk exception.
            const auto kind = kinds.empty() ? hpack_name::classify(name) : kinds[position++];
            const auto index = static_cast<std::uint8_t>(kind & ~hpack_name::value_flags);
            if (index < values.size())
            {
                if (regular || state.received_head || (pseudo & (1U << index)) != 0)
                {
                    return false;
                }
                pseudo |= 1U << index;
                values[index] = value;
                checked_authority |= index == hpack_name::authority && (kind & hpack_name::checked);
                continue;
            }
            regular = true;
            if (index == hpack_name::regular)
            {
                if (kind == hpack_name::regular && !valid_field_value(value))
                {
                    return false;
                }
                continue;
            }
            // For TE and Content-Length, an exact lowercase name and a
            // complete value parse also exclude controls and stray whitespace.
            if (name == "te")
            {
                if (!server || state.received_head || !ascii::iequals(value, "trailers"))
                {
                    return false;
                }
                continue;
            }
            if (name == "content-length")
            {
                std::uint64_t bytes = 0;
                const auto result = std::from_chars(value.data(), value.data() + value.size(), bytes);
                if (state.received_head || result.ec != std::errc{} || result.ptr != value.data() + value.size()
                    || (length && *length != bytes))
                {
                    return false;
                }
                length = bytes;
                continue;
            }
            if (name == "host")
            {
                if (state.received_head || !host.empty() || !valid_authority_field(value))
                {
                    return false;
                }
                host = value;
                continue;
            }
            if (!valid_field_value(value))
            {
                return false;
            }
            // Only repeated Cookie fields need a second pass over the
            // application's headers. The value was checked above.
            if (name == "cookie")
            {
                state.merge_cookies = saw_cookie;
                saw_cookie = true;
            }
            else if (name == "priority")
            {
                requested_priority = http::parse_priority(value);
            }
            // An unknown pseudo-field also fails the regular field name grammar.
            else if (!valid_regular_field(name, value))
            {
                return false;
            }
        }
        if (state.received_head)
        {
            return end_stream && (!state.content_length || state.received_bytes == *state.content_length);
        }
        const auto& [method, scheme, path, authority, protocol, status] = values;
        if (server)
        {
            constexpr unsigned status_bit = 1U << 5;
            constexpr unsigned protocol_bit = 1U << 4;
            // The common HTTP methods and schemes are complete valid tokens.
            // Keep the full grammar for extension methods and other schemes.
            if ((pseudo & status_bit) != 0 || (method != "GET" && method != "POST" && !valid_token(method))
                || ((pseudo & (1U << 3)) != 0 && !checked_authority && !valid_authority_field(authority))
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
                (scheme != "http" && scheme != "https" && !valid_scheme(scheme)) || (authority.empty() && host.empty())
                || !valid_path(path, method)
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
            if (state.no_response_body && code >= 200 && code != 204 && code != 205)
            {
                state.response().representation_length = length;
            }
            if (state.no_response_body || tunnel)
            {
                length.reset();
            }
        }
        state.content_length = length;
        return !end_stream || !length || *length == 0;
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

    void read_priority_update(std::string_view payload)
    {
        const auto id = static_cast<std::int32_t>(read_uint(payload.substr(0, 4)) & stream_id_mask);
        if (id == 0 || id % 2 == 0)
        {
            fail(protocol_error);
            return;
        }
        const auto value = http::parse_priority(payload.substr(4));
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
        if (section ? (head.type != continuation || head.stream_id != section->start.head.stream_id)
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

    bool writable(const stream& state) const
    {
        return state.has_body() && !state.deferred
               && (state.data_finished || (send_window > 0 && state.send_window > 0));
    }

    stream_table::iterator choose_data(stream_table::iterator first)
    {
        const bool give_turn = data_bytes - last_fair_service >= service_interval;
        auto chosen = streams.end();
        for (auto it = first; it != streams.end(); ++it)
        {
            const auto& item = it->second;
            // Local HEADERS are sent in ID order. The remaining client streams
            // are still waiting for a concurrency slot or the next write.
            if (!server && it->first > last_local_stream)
            {
                break;
            }
            if (!writable(item))
            {
                starved = starved || (!item.deferred && item.has_body());
                continue;
            }
            if (give_turn)
            {
                if (chosen == streams.end() || item.last_service < chosen->second.last_service)
                {
                    chosen = it;
                }
                // No higher ID opened earlier, so it cannot win a service
                // tie. Keep scanning for stalls unless the total DATA since
                // opening is less than every later stream's initial credit.
                if (item.service_at_open
                    && (starved
                        || (send_window > 0 && std::cmp_less(data_bytes - item.last_service, peer_initial_window))))
                {
                    break;
                }
                continue;
            }
            if (!prioritized)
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
        return chosen;
    }

    bool gather_data(
        output_batch& batch,
        stream& item,
        std::uint8_t flags,
        std::int32_t id,
        std::string_view payload,
        bool borrow
    )
    {
        const auto available = bounds.max_queued_output_bytes - queued.size() - gathered_bytes;
        if (payload.empty() || frame_header_size + payload.size() > available)
        {
            return false;
        }
        const auto append = [&]() -> output_batch::body&
        {
            write_frame_header(queued, data, flags, id, payload.size());
            gathered_bytes += payload.size();
            auto& part = batch.bodies.emplace_back();
            part.header_end = queued.size();
            part.wire_end = queued.size() + gathered_bytes;
            part.length = payload.size();
            return part;
        };
        if (borrow)
        {
            append().borrowed = payload.data();
            return true;
        }
        const auto& owner = item.split_body ? *item.split_body : item.outgoing;
        // A whole small body costs less to copy next to its frame header than
        // to keep an owner and two extra scatter/gather entries. A split DATA
        // frame must still retain its original owner across credit updates.
        if (payload.size() <= inline_body_limit && payload.size() == owner.size())
        {
            return false;
        }
        // Only stream-owned bytes can outlive the body source. The remaining view is always a suffix.
        const auto remaining = item.buffered_body.size();
        if (remaining > owner.size() || payload.size() > owner.size() - remaining)
        {
            return false;
        }
        const auto begin = owner.size() - remaining - payload.size();
        if (owner.data() + begin != payload.data())
        {
            return false;
        }
        // Fragmenting a full TLS record can force a copy of the entire
        // record. Keep tiny pieces and excess fragments next to their
        // headers. This only changes the scatter list, never frame sizing.
        const bool short_slice = payload.size() < default_frame_size / 2;
        const bool inline_tls =
            item.split_body && batch.fit_data_to_write && batch.synchronous_write && batch.inline_limit >= write_budget;
        if (short_slice && inline_tls
            && (payload.size() < default_frame_size / 8
                || !batch.fits_record(queued.size() + gathered_bytes + frame_header_size, payload.size())))
        {
            return false;
        }
        const auto retention_limit = std::min(batch_size, bounds.max_queued_output_bytes);
        // Charge a shared allocation once across consecutive frames. A
        // transient pin was never charged and cannot extend into a retry.
        const bool adjacent = item.split_body && !batch.bodies.empty() && batch.bodies.back().owner == item.split_body;
        const bool retained = adjacent && !batch.bodies.back().borrowed;
        const auto extra = retained ? 0 : owner.capacity();
        const bool transient = extra > retention_limit - batch.retained_capacity;
        if (transient)
        {
            // Gathered TLS can also pin the next shared allocation when the
            // aggregate would exceed the limit. finish_borrow materializes
            // outstanding frames before a short write can suspend the pump.
            const bool can_pin = owner.capacity() > retention_limit || (batch.fit_data_to_write && item.split_body);
            // A short tail must not introduce another oversized allocation.
            if (!can_pin || !batch.synchronous_write
                || (short_slice && (!inline_tls || (!adjacent && owner.capacity() > retention_limit))))
            {
                return false;
            }
        }
        else
        {
            batch.retained_capacity += extra;
        }
        auto& part = append();
        if (!transient && !item.split_body && payload.size() == owner.size())
        {
            part.payload = std::move(item.outgoing);
        }
        else
        {
            if (!item.split_body)
            {
                item.split_body =
                    std::allocate_shared<std::string>(reactor_allocator<std::string>{}, std::move(item.outgoing));
                item.buffered_body = std::string_view(*item.split_body).substr(begin + payload.size());
            }
            // A vector growth may have relocated earlier descriptors. Move
            // the pin after appending instead of incrementing the shared
            // file's reference count once per DATA frame.
            if (adjacent)
            {
                part.owner = std::move(batch.bodies[batch.bodies.size() - 2].owner);
            }
            else
            {
                part.owner = remaining ? item.split_body : std::move(item.split_body);
            }
            (transient ? part.borrowed : part.pinned) = part.owner->data() + begin;
        }
        return true;
    }

    // The application side, which raises no handler event.

    stream_table& open_streams() noexcept
    {
        return streams;
    }

    std::int32_t connection_send_window() const noexcept
    {
        return static_cast<std::int32_t>(send_window);
    }

    bool can_submit() const noexcept
    {
        return !server && !failed && !local_goaway && !peer_goaway && next_stream <= stream_id_mask;
    }

    std::uint32_t peer_concurrency_limit() const noexcept
    {
        return peer_concurrency;
    }

    bool extended_connect() const noexcept
    {
        return peer_connect;
    }

    // The error code of the GOAWAY that failed the connection, sent or received; no_error otherwise.
    std::uint32_t connection_error() const noexcept
    {
        return error;
    }

    bool want_read() const noexcept
    {
        return !failed && (!peer_goaway || !streams.empty());
    }

    bool want_write()
    {
        if (!queued.empty() || !local_resets.empty() || !local_ends.empty())
        {
            return true;
        }
        return !failed
               && ((!local_requests.empty() && active_local < peer_concurrency)
                   || choose_data(streams.begin()) != streams.end());
    }

    void check_timeout(clock::time_point at)
    {
        if (settings_sent && at - *settings_sent >= bounds.settings_ack_timeout)
        {
            fail(settings_timeout);
        }
    }

    // Sends GOAWAY. An error code fails the connection; no_error only stops new streams.
    void terminate(std::uint32_t code)
    {
        if (code != no_error)
        {
            fail(code);
        }
        else if (!local_goaway)
        {
            send_goaway(code);
        }
    }

    bool output_blocked() const noexcept
    {
        return output_overflow;
    }

    // Total DATA payload bytes sent.
    std::uint64_t sent_data_bytes() const noexcept
    {
        return data_bytes;
    }

    // At the last take_output, some stream had body data ready that flow control did not let it send.
    bool credit_starved() const noexcept
    {
        return starved;
    }

    std::exception_ptr handler_failure() const noexcept
    {
        return handler_error;
    }

    void set_connection_receive_window(std::uint32_t size)
    {
        if (size > initial_window)
        {
            std::string update;
            append_uint(update, size - initial_window, 4);
            send_frame(window_update, flag_none, 0, update, true);
            receive_window.available = size;
        }
    }

    void consume_connection(std::size_t size)
    {
        credit(receive_window, 0, size);
    }

    void consume_stream(std::int32_t id, stream& item, std::size_t size)
    {
        if (!item.remote_closed)
        {
            credit(item.receive_window, id, size);
        }
    }

    void submit_settings(std::span<const setting> entries)
    {
        std::string payload;
        payload.reserve(entries.size() * 6);
        for (const auto& entry : entries)
        {
            append_uint(payload, entry.id, 2);
            append_uint(payload, entry.value, 4);
            if (entry.id == settings_initial_window_size)
            {
                advertised_receive_window = entry.value;
            }
        }
        send_frame(settings, flag_none, 0, payload);
        settings_sent = clock::now();
    }

    // Queuing does not call the handler. The caller finishes populating the
    // stable stream state before asking the engine to generate output.
    std::pair<std::int32_t, stream&> submit_request(http::header_map fields, body_source body)
    {
        if (!can_submit())
        {
            throw http::protocol_error("HTTP/2: the connection cannot open another stream");
        }
        const auto id = static_cast<std::int32_t>(next_stream);
        next_stream += 2;
        auto& item = open_stream(id);
        const auto method = fields.get(":method");
        item.head_request = method == "HEAD";
        item.connect_request = method == "CONNECT";
        item.client().pending_head = std::move(fields);
        item.set_body(body);
        local_requests.push_back(id);
        return {id, item};
    }

    void submit_informational(std::int32_t id, const http::header_map& fields)
    {
        send_headers(id, fields, flag_none);
    }

    void submit_response(
        std::int32_t id,
        const http::header_map& fields,
        body_source body,
        hpack_encoding* cached = nullptr
    )
    {
        submit_response(id, streams.at(id), fields, body, cached);
    }

    void submit_response(std::int32_t id, stream& item, const http::header_map& fields, body_source body, auto* cached)
    {
        const bool has_body = body.has_body();
        const auto flags = has_body ? flag_none : flag_end_stream;
        const auto before = queued.size();
        if (cached)
        {
            send_header_block(id, encoder.encode(fields, *cached), flags);
        }
        else
        {
            send_headers(id, fields, flags);
        }
        if (auto* observation = item.delivery.get(); observation && !failed)
        {
            observation->sent_head();
            observation->bytes = queued.size() - before;
            if (!has_body)
            {
                item.delivery.finish(false);
            }
        }
        if (has_body)
        {
            item.set_body(body);
            if (item.last_service != data_bytes)
            {
                item.service_at_open = false;
                item.last_service = data_bytes;
            }
        }
        else
        {
            item.local_closed = true;
            // Closing raises a handler event. Defer it until the driver returns from submission.
            if (item.remote_closed)
            {
                local_ends.push_back(id);
            }
        }
    }

    // Queues RST_STREAM. The stream closes at the next take_output.
    void submit_reset(std::int32_t id, std::uint32_t code)
    {
        local_resets.emplace_back(id, code);
    }
};
} // namespace detail

// One HTTP/2 connection: framing, HPACK, flow control, stream states, priorities and the flood limits. It performs no
// I/O. receive() and take_output() raise the events of Handler, an engine_handler, as they happen.
template <class Handler>
class engine : detail::engine_state
{
    struct parsing_scope
    {
        bool& busy;

        explicit parsing_scope(bool& flag) noexcept
            : busy(flag)
        {
            busy = true;
        }

        parsing_scope(const parsing_scope&) = delete;
        parsing_scope& operator=(const parsing_scope&) = delete;
        parsing_scope(parsing_scope&&) = delete;
        parsing_scope& operator=(parsing_scope&&) = delete;

        ~parsing_scope()
        {
            busy = false;
        }
    };

public:
    engine(bool server, const limits& bounds, Handler& handler)
        : engine_state(server, bounds)
        , events_(handler)
    {
        static_assert(engine_handler<Handler>);
    }

    ~engine() = default;
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;

    using engine_state::can_submit;
    using engine_state::check_timeout;
    using engine_state::connection_error;
    using engine_state::connection_send_window;
    using engine_state::consume_connection;
    using engine_state::consume_stream;
    using engine_state::credit_starved;
    using engine_state::extended_connect;
    using engine_state::handler_failure;
    using engine_state::inline_body_limit;
    using engine_state::open_streams;
    using engine_state::output_blocked;
    using engine_state::parse_errors;
    using engine_state::peer_concurrency_limit;
    using engine_state::sent_data_bytes;
    using engine_state::set_connection_receive_window;
    using engine_state::submit_informational;
    using engine_state::submit_request;
    using engine_state::submit_reset;
    using engine_state::submit_response;
    using engine_state::submit_settings;
    using engine_state::terminate;
    using engine_state::want_read;
    using engine_state::want_write;

    // Speculate only on complete reads at an idle server. No table update,
    // control frame, open upload or new priority may be skipped. On a miss
    // the caller discards its private rows and parses the entire read normally.
    template <class Rows, class Prepare, class Collect, class Admit, class Batch = std::nullptr_t>
    bool collect_requests(
        std::string_view bytes,
        std::size_t slots,
        Rows& rows,
        Prepare prepare,
        Collect collect,
        Admit admit,
        Batch admit_batch = nullptr
    )
    {
        if (!server || failed || receiving || first_frame || !input.empty() || section || local_goaway || peer_goaway
            || !streams.empty() || !idle_priorities.empty() || prioritized || !local_ends.empty()
            || !local_resets.empty() || !queued.empty() || !bounds.max_header_block_frames
            || accepted >= bounds.max_requests_per_connection)
        {
            return false;
        }
        parsing_scope active{receiving};
        const auto limit =
            std::min({slots, bounds.max_concurrent_streams, bounds.max_requests_per_connection - accepted});
        previous.block.clear();
        auto last = last_peer_stream;
        const auto saved = last_processed_stream;
        const auto arrived = clock::now();
        while (!bytes.empty())
        {
            const auto head = read_frame_header(bytes);
            if (!head || rows.size() == limit || head->type != headers
                || head->flags != (flag_end_headers | flag_end_stream) || head->stream_id <= last
                || !(static_cast<std::uint32_t>(head->stream_id) & 1U)
                || head->length > std::min<std::size_t>(default_frame_size, bounds.max_header_block_bytes)
                || frame_header_size + head->length > bytes.size())
            {
                return false;
            }
            const auto block = bytes.substr(frame_header_size, head->length);
            last = head->stream_id;
            bool complete = false;
            // Keep the normal failure boundary for field delivery, including
            // the ID carried in GOAWAY if copying an owned field throws.
            last_processed_stream = last;
            if (!deliver(
                    [&]
                    {
                        auto& row = prepare(last);
                        complete = decoder.decode_request(
                                       block,
                                       bounds.max_header_bytes,
                                       bounds.max_decoded_header_bytes,
                                       bounds.max_header_fields,
                                       row
                                   )
                                   && collect(row);
                    }
                ))
            {
                return true;
            }
            last_processed_stream = saved;
            if (!complete)
            {
                return false;
            }
            bytes.remove_prefix(frame_header_size + head->length);
        }
        if (rows.empty())
        {
            return false;
        }
        now = arrived;
        // A batch proven to use one read-only synchronous handler needs
        // no stream selection callbacks. Publish its IDs only after the
        // complete read passed preflight.
        if constexpr (!std::same_as<Batch, std::nullptr_t>)
        {
            static_assert(noexcept(admit_batch(rows.size())));
            if (admit_batch(rows.size()))
            {
                last_peer_stream = last_processed_stream = last;
                accepted += rows.size();
                return true;
            }
        }
        // Select streams and pin dynamic routes once, in arrival order,
        // after the whole read has passed preflight. No replay beyond here.
        for (auto& row : rows)
        {
            last_peer_stream = last_processed_stream = row.id;
            ++accepted;
            if (!deliver([&] { admit(row); }))
            {
                break;
            }
        }
        return true;
    }

    // An admitted short request can outlive its turn. It has already
    // consumed an ID and a request slot; promote it without charging either.
    stream& expand_request(std::int32_t id)
    {
        auto& item = open_stream(id);
        item.received_head = true;
        item.remote_closed = true;
        item.counted = true;
        item.incoming_complete = true;
        return item;
    }

    void submit_short_head(std::int32_t id, const http::header_map& fields, auto& cache)
    {
        send_header_block(id, encoder.encode(fields, cache), flag_none);
    }

    // A gathered TLS turn can build HEADERS and DATA together while the
    // reply is hot. Neither the bytes nor the DATA credit are published
    // until every handler has returned a complete short reply.
    struct short_pairs
    {
        std::string* frames;
        std::uint64_t payload = 0;

        explicit short_pairs(std::string* scratch)
            : frames(scratch)
        {
            if (frames)
            {
                frames->clear();
            }
        }
    };

    void restore_short_heads(short_pairs& pending)
    {
        if (auto* frames = std::exchange(pending.frames, nullptr))
        {
            // The encoder has already advanced. Recover only the original
            // HEADERS, in order, without replaying an HPACK insertion.
            std::string_view input(*frames);
            while (!input.empty() && !failed)
            {
                const auto frame = read_frame_header(input);
                if (!frame || frame->length > input.size() - frame_header_size)
                {
                    throw std::logic_error("incomplete HTTP/2 short response");
                }
                input.remove_prefix(frame_header_size);
                if (frame->type == headers)
                {
                    send_frame(headers, flag_end_headers, frame->stream_id, input.substr(0, frame->length));
                }
                input.remove_prefix(frame->length);
            }
            frames->clear();
        }
    }

    void submit_short_pair(
        short_pairs& pending,
        std::int32_t id,
        const http::header_map& fields,
        auto& cache,
        std::string_view body
    )
    {
        const auto& block = encoder.encode(fields, cache);
        const auto limit = std::min(batch_size, bounds.max_queued_output_bytes);
        // Leave the same minimum room for the last DATA as frame_short.
        if (pending.frames && !failed && queued.empty() && block.size() <= peer_max_frame && !body.empty()
            && body.size() <= inline_body_limit && std::cmp_less_equal(pending.payload + body.size(), send_window)
            && std::cmp_less_equal(body.size(), peer_initial_window)
            && data_bytes - last_fair_service + pending.payload < service_interval
            && pending.frames->size() + 2 * frame_header_size + block.size() + std::max(body.size(), frame_header_size)
                   <= limit)
        {
            // Four single-byte field indices fit the common managed head.
            // Append both frame headers, the encoded fields and the actual
            // payload together, without relying on a stable table revision.
            constexpr auto word = sizeof(std::uint32_t);
            if (block.size() == word)
            {
                const auto head = make_frame_header(headers, flag_end_headers, id, word);
                const auto tail = make_frame_header(data, flag_end_stream, id, body.size());
                constexpr auto prefix = 2 * frame_header_size + word;
                // Only the prefix filled below is appended.
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
                std::array<char, prefix + inline_body_limit> bytes;
                std::memcpy(bytes.data(), head.data(), head.size());
                std::memcpy(bytes.data() + head.size(), block.data(), word);
                std::memcpy(bytes.data() + head.size() + word, tail.data(), tail.size());
                std::memcpy(bytes.data() + prefix, body.data(), body.size());
                pending.frames->append(bytes.data(), prefix + body.size());
            }
            else
            {
                write_frame(*pending.frames, headers, flag_end_headers, id, block);
                write_frame(*pending.frames, data, flag_end_stream, id, body);
            }
            pending.payload += body.size();
            return;
        }
        restore_short_heads(pending);
        send_header_block(id, block, flag_none);
    }

    void commit_short_pairs(short_pairs& pending, std::int32_t last)
    {
        queued.swap(*std::exchange(pending.frames, nullptr));
        send_window -= static_cast<std::int64_t>(pending.payload);
        data_bytes += pending.payload;
        last_incremental[http::priority_parameters{}.urgency] = last;
    }

    bool finish_short(const auto& rows, std::string& staging, bool pair)
    {
        const auto part = [&](const auto& row) { return short_body{row.id, row.body, peer_initial_window}; };
        auto credit = send_window;
        auto sent = data_bytes;
        // One stream already has its entire HEADERS prefix in queued.
        if (!(pair && rows.size() > 1 ? frame_short<false>(rows, staging, part, credit, sent)
                                      : frame_short<true>(rows, staging, part, credit, sent)))
        {
            return false;
        }
        send_window = credit;
        data_bytes = sent;
        last_incremental[http::priority_parameters{}.urgency] = rows.back().id;
        return true;
    }

    // Header blocks completed by the same input delivery share its arrival
    // time, including those completed by a CONTINUATION.
    [[nodiscard]] clock::time_point received_at() const noexcept
    {
        return now;
    }

    // Parses all of `bytes`, keeping an incomplete frame for the next call.
    void receive(std::string_view bytes)
    {
        if (failed)
        {
            return;
        }
        // Handler callbacks may drive other connections, but the current decoder, stream
        // table and input buffer remain borrowed until this delivery returns.
        if (receiving)
        {
            fail(protocol_error);
            return;
        }

        parsing_scope active{receiving};

        now = clock::now();
        if (preface_bytes < client_preface.size())
        {
            const auto count = std::min(bytes.size(), client_preface.size() - preface_bytes);
            if (bytes.substr(0, count) != client_preface.substr(preface_bytes, count))
            {
                fail(protocol_error);
                return;
            }
            preface_bytes += count;
            bytes.remove_prefix(count);
        }
        if (!input.empty())
        {
            // TCP passes at most one maximum-sized frame per read. Preserve only an incomplete suffix.
            input.append(bytes);
            const auto consumed = parse(input);
            input.erase(0, consumed);
        }
        else
        {
            bytes.remove_prefix(parse(bytes));
            input.assign(bytes);
        }
        if (failed)
        {
            input.clear();
        }
    }

    // Storage owned by the parser and the next output queue, excluding the batch held by the driver.
    [[nodiscard]] std::size_t scratch_capacity() const noexcept
    {
        return input.capacity() + queued.capacity();
    }

    // The two strings trade places on each batch. Keep both during
    // flow-control stalls. A partial frame belongs to the parser even
    // when there are no open streams.
    void trim_scratch(std::string& output, std::size_t keep = 0) noexcept
    {
        if (streams.empty() && output.empty())
        {
            streams.trim_idle();
            for (auto* bytes : {&queued, &output, &input})
            {
                if (bytes->empty() && bytes->capacity() > keep)
                {
                    std::string{}.swap(*bytes);
                }
            }
        }
    }

    void trim_scratch(output_batch& output) noexcept
    {
        if (output.size() == 0 && output.bodies.empty() && streams.empty())
        {
            trim_scratch(output.bytes);
            std::vector<output_batch::body>{}.swap(output.bodies);
        }
    }

    void take_output(std::string& output, bool trim_idle = false)
    {
        take_output(output, nullptr, trim_idle);
    }

    void take_output(output_batch& output, bool trim_idle = false)
    {
        output.bodies.clear();
        output.retained_capacity = 0;
        take_output(output.bytes, &output, trim_idle);
    }

private:
    Handler& events_;

    // Raises one handler event. A throw fails the connection.
    template <class Event>
    bool deliver(Event&& event)
    {
        try
        {
            std::forward<Event>(event)();
            return true;
        }
        catch (...)
        {
            handler_error = std::current_exception();
        }
        fail(internal_error);
        return false;
    }

    void retire(stream_table::iterator it, std::uint32_t code)
    {
        if (it != streams.end())
        {
            const auto id = it->first;
            if (!server && id <= last_local_stream)
            {
                --active_local;
            }
            deliver([&] { events_.on_close(id, it->second, code); });
            streams.erase(it);
        }
    }

    void retire(std::int32_t id, std::uint32_t code)
    {
        retire(streams.find(id), code);
    }

    void reset(std::int32_t id, std::uint32_t code, bool peer_error = true)
    {
        if (failed || (peer_error && !allow(reset_rate, bounds.max_resets_per_window)))
        {
            return;
        }
        if (peer_error)
        {
            note_error(code);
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

    template <class Fields>
    void deliver_validated(detail::field_section& pending, stream& state, Fields& fields, std::size_t list_size)
    {
        const auto id = pending.head.stream_id;
        const auto kind = pending.kind;
        const bool ended = detail::has_flag(pending.head, flag_end_stream);
        if (kind == block_kind::request)
        {
            last_processed_stream = id;
        }
        const auto delivered = deliver(
            [&]
            {
                events_.on_headers_begin(id, state, kind, ended);
                events_.on_fields(id, state, fields, list_size);
                events_.on_headers_end(id, state, kind, ended);
            }
        );
        if (delivered && ended)
        {
            state.remote_closed = true;
            if (state.local_closed)
            {
                retire(id, no_error);
            }
        }
    }

    // In an initial request, four distinct pseudo-fields in any order
    // plus checked ordinary fields require no other stream state. Only
    // the static table marks methods (GET and POST) and schemes checked.
    static bool basic_request(const hpack_field_block& views, bool& site)
    {
        if (views.count < 4)
        {
            return false;
        }
        using names = hpack_name;
        const auto& kinds = views.kinds;
        const auto& roles = names::roles;
        const auto mask = static_cast<unsigned>(roles[kinds[0]]) | roles[kinds[1]] | roles[kinds[2]] | roles[kinds[3]];
        if ((mask & names::required) != names::required)
        {
            return false;
        }
        for (std::size_t i = 4; i < views.count; ++i)
        {
            if (kinds[i] != (names::regular | names::checked))
            {
                return false;
            }
        }
        for (std::size_t i = 0; i < 4; ++i)
        {
            if (kinds[i] == names::path && !http::multiplex_fields::valid_path(views.entries[i].value, {}))
            {
                return false;
            }
        }
        // Exactly one :authority and no Host. Only complete indexed
        // entries can attest to a site name, never references to a name.
        site = (mask & names::site) != 0;
        return true;
    }

    // Replays or decodes a field section into borrowed views. False leaves the section to a full decode.
    bool finish_borrowed(detail::field_section& pending, std::string_view block, stream& state)
    {
        const bool ended = detail::has_flag(pending.head, flag_end_stream);
        const bool cacheable = http::detail::cache_request_fields && pending.kind == block_kind::request;
        auto& views = previous.fields;
        if (cacheable && !previous.block.empty() && ended == previous.end_stream && previous.block == block)
        {
            state.received_head = true;
            state.merge_cookies = previous.merge_cookies;
            state.head_request = previous.head_request;
            state.site_host = previous.site_host;
            state.connect_request = previous.connect_request;
            state.content_length = previous.content_length;
            if (!state.priority_overridden)
            {
                state.priority = previous.priority;
            }
            auto fields = std::span(views.entries).first(views.count);
            deliver_validated(pending, state, fields, views.list_size);
            return true;
        }
        previous.block.clear();
        if (!decoder.decode_views(
                block,
                bounds.max_header_bytes,
                bounds.max_decoded_header_bytes,
                bounds.max_header_fields,
                views
            ))
        {
            return false;
        }
        auto fields = std::span(views.entries).first(views.count);
        bool site = false;
        if (pending.kind == block_kind::request && basic_request(views, site))
        {
            state.site_host = site;
            state.received_head = true;
        }
        else if (!validate_fields(fields, state, ended, views.kinds))
        {
            reset(pending.head.stream_id, protocol_error);
            return true;
        }
        if (cacheable && !state.priority_overridden)
        {
            previous.block.assign(block);
            previous.end_stream = ended;
            previous.merge_cookies = state.merge_cookies;
            previous.head_request = state.head_request;
            previous.site_host = state.site_host;
            previous.connect_request = state.connect_request;
            previous.content_length = state.content_length;
            previous.priority = state.priority;
        }
        deliver_validated(pending, state, fields, views.list_size);
        return true;
    }

    void finish_headers(detail::field_section& pending, std::string_view block, stream* current)
    {
        if constexpr (replaying_handler<Handler>)
        {
            if (current && pending.stream_error == no_error && finish_borrowed(pending, block, *current))
            {
                return;
            }
        }
        previous.block.clear();
        auto decoded = decoder.decode(
            block,
            bounds.max_header_bytes,
            bounds.max_decoded_header_bytes,
            bounds.max_header_fields,
            current && pending.stream_error == no_error
        );
        if (decoded.error != hpack_error::none)
        {
            fail(decoded.error == hpack_error::header_limit ? enhance_your_calm : compression_error);
            return;
        }
        const auto id = pending.head.stream_id;
        if (pending.stream_error != no_error)
        {
            reset(id, pending.stream_error);
            if (!failed && !local_goaway && accepted == bounds.max_requests_per_connection)
            {
                send_goaway(no_error);
            }
            return;
        }
        if (!current)
        {
            return;
        }
        auto& state = *current;
        if (!validate_fields(decoded.fields, state, detail::has_flag(pending.head, flag_end_stream)))
        {
            reset(id, protocol_error);
            return;
        }
        deliver_validated(pending, state, decoded.fields, decoded.list_size);
    }

    void append_headers(detail::partial_section& pending, const frame_header& head, std::string_view payload)
    {
        if (++pending.count > bounds.max_header_block_frames
            || payload.size() > bounds.max_header_block_bytes - pending.block.size())
        {
            fail(enhance_your_calm);
            return;
        }
        pending.block.append(payload);
        if (detail::has_flag(head, flag_end_headers))
        {
            // The stream may have been canceled between frames. Its field section
            // still contributes to the connection-wide HPACK table.
            const auto it = streams.find(head.stream_id);
            finish_headers(pending.start, pending.block, it == streams.end() ? nullptr : &it->second);
            section.reset();
        }
    }

    void read_headers(const frame_header& head, std::string_view payload)
    {
        if (!unpad(head, payload))
        {
            return;
        }
        const auto id = head.stream_id;
        detail::field_section pending{head};
        if (detail::has_flag(head, flag_priority))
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
        // Stream identifiers increase strictly for a new request. Only
        // existing streams (e.g. trailers) need a tree lookup here.
        const bool opening = idle(id);
        if (id % 2 == 0 || (!server && opening))
        {
            fail(protocol_error);
            return;
        }
        const auto it = opening ? streams.end() : streams.find(id);
        auto* current = it == streams.end() ? nullptr : &it->second;
        if (current && current->remote_closed)
        {
            pending.stream_error = stream_closed;
        }
        else if (!current && !opening)
        {
            if (!resets_sent.contains(id))
            {
                fail(stream_closed);
                return;
            }
        }
        else if (!current)
        {
            last_peer_stream = id;
            pending.kind = block_kind::request;
            std::optional<http::priority_parameters> saved;
            if (!idle_priorities.empty())
            {
                const auto end = idle_priorities.upper_bound(id);
                if (end != idle_priorities.begin() && std::prev(end)->first == id)
                {
                    saved = std::prev(end)->second;
                }
                idle_priorities.erase(idle_priorities.begin(), end);
            }
            if (local_goaway || peer_goaway || streams.size() + idle_priorities.size() >= bounds.max_concurrent_streams
                || accepted == bounds.max_requests_per_connection)
            {
                pending.stream_error = refused_stream;
            }
            else
            {
                ++accepted;
                current = &open_stream(id);
                if (saved)
                {
                    current->priority = *saved;
                    current->priority_overridden = true;
                }
            }
        }
        // Keep state across reads only for a fragmented field section. A complete
        // HEADERS frame uses the stream we just found and the current input bytes.
        if (!bounds.max_header_block_frames || payload.size() > bounds.max_header_block_bytes)
        {
            fail(enhance_your_calm);
        }
        else if (detail::has_flag(head, flag_end_headers))
        {
            finish_headers(pending, payload, current);
        }
        else
        {
            auto& partial = section.emplace();
            partial.start = pending;
            partial.block.assign(payload);
        }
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
        if (payload.empty() && !detail::has_flag(head, flag_end_stream)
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
        const bool ended = detail::has_flag(head, flag_end_stream);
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
        if (!payload.empty())
        {
            if (!deliver([&] { events_.on_data(id, state, payload); }))
            {
                return;
            }
            received_data_since_probe = true;
        }
        if (ended && deliver([&] { events_.on_end_stream(id, state); }))
        {
            state.remote_closed = true;
            if (state.local_closed)
            {
                retire(it, no_error);
            }
        }
    }

    void read_settings(const frame_header& head, std::string_view payload)
    {
        if (!allow(settings_rate, bounds.max_settings_per_window))
        {
            return;
        }
        if (detail::has_flag(head, flag_ack))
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
            deliver([&] { events_.on_settings(true); });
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
        deliver([&] { events_.on_settings(false); });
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

    void read_goaway(std::string_view payload)
    {
        const auto id = read_uint(payload.substr(0, 4)) & stream_id_mask;
        if (id > peer_last_stream)
        {
            fail(protocol_error);
            return;
        }
        peer_last_stream = id;
        peer_goaway = true;
        const auto code = read_uint(payload.substr(4, 4));
        if (!deliver([&] { events_.on_goaway(code); }))
        {
            return;
        }
        if (code != no_error)
        {
            failed = true;
            error = code;
        }
        if (!server)
        {
            local_requests.clear();
            for (auto it = streams.begin(); it != streams.end();)
            {
                const auto current = it++;
                if (current->first > last_local_stream || std::cmp_greater(current->first, id))
                {
                    retire(current, refused_stream);
                }
            }
        }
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
                if (allow_ping(detail::has_flag(head, flag_ack)) && !detail::has_flag(head, flag_ack))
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
                else if (allow(reset_rate, bounds.max_resets_per_window) && deliver([&] { events_.on_peer_reset(id); }))
                {
                    retire(id, read_uint(payload));
                }
                break;
            case goaway:
                read_goaway(payload);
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

    void produce_data(stream_table::iterator selected, output_batch* batch, std::size_t payload_limit)
    {
        const auto id = selected->first;
        auto& item = selected->second;
        const auto capacity = static_cast<std::size_t>(std::max<std::int64_t>(
            0,
            std::min({send_window, item.send_window, static_cast<std::int64_t>(payload_limit)})
        ));
        auto status = body_status::more;
        const bool buffered = !item.buffered_body.empty();
        bool borrow = false;
        std::string_view payload;
        if (buffered)
        {
            payload = item.buffered_body.substr(0, capacity);
            item.buffered_body.remove_prefix(payload.size());
            if (item.buffered_body.empty())
            {
                status = item.has_trailers() ? body_status::trailers : body_status::end;
            }
        }
        else
        {
            body_chunk chunk;
            if (!deliver([&] { chunk = events_.provide(id, item, capacity); }))
            {
                return;
            }
            if (chunk.status == body_status::deferred)
            {
                item.deferred = true;
                return;
            }
            if (chunk.bytes.size() > capacity)
            {
                fail(internal_error);
                return;
            }
            status = chunk.status;
            // Keep small fragments inline to limit the number of scatter/gather entries.
            payload = chunk.bytes;
            borrow = chunk.borrow_through_write && batch && batch->synchronous_write
                     && payload.size() >= default_frame_size / 2;
        }
        const bool end = status == body_status::end;
        if (!payload.empty() || end)
        {
            const auto flags_out = end ? flag_end_stream : flag_none;
            if (!batch || (!buffered && !borrow) || !gather_data(*batch, item, flags_out, id, payload, borrow))
            {
                send_frame(data, flags_out, id, payload);
            }
        }
        finish_data(selected, status, payload.size());
    }

    void finish_data(stream_table::iterator selected, body_status status, std::size_t size)
    {
        const auto id = selected->first;
        auto& item = selected->second;
        const auto count = static_cast<std::int64_t>(size);
        const bool end = status == body_status::end;
        const bool eof = end || status == body_status::trailers;
        if (auto* observation = item.delivery.get(); observation && !failed && (count || end))
        {
            observation->accepted(frame_header_size + size, size);
        }
        send_window -= count;
        item.send_window -= count;
        // A provider with no bytes must not consume a waiting stream's turn.
        if (count != 0 && data_bytes - last_fair_service >= service_interval)
        {
            last_fair_service = data_bytes;
        }
        data_bytes += static_cast<std::uint64_t>(count);
        item.service_at_open = false;
        item.last_service = data_bytes;
        last_incremental[item.priority.urgency] = id;
        if (eof)
        {
            item.set_body({});
            item.split_body.reset();
            if (!end)
            {
                const auto before = queued.size();
                send_headers(id, item.outgoing_trailers(), flag_end_stream);
                if (auto* observation = item.delivery.get(); observation && !failed)
                {
                    observation->bytes += queued.size() - before;
                }
            }
            item.delivery.finish(failed);
            item.local_closed = true;
            if (item.remote_closed)
            {
                retire(selected, no_error);
            }
        }
        else if (count == 0 || status == body_status::pause)
        {
            item.deferred = true;
        }
    }

    // Server sessions can retire a complete turn without stream callbacks.
    // Other handlers still receive on_close for every individual stream.
    static constexpr bool batch_retirement = requires(Handler& handler, stream& item) {
        { handler.retire_buffered(item) } noexcept;
    };

    struct short_body
    {
        std::int32_t id = 0;
        std::string_view payload;
        std::int64_t window = 0;
    };

    // Both ordinary streams and short requests use exactly the same
    // transactional DATA pass. Keep HEADERS and all credit intact on a miss.
    template <bool headers_first, class Rows, class Inspect>
    bool frame_short(const Rows& rows, std::string& output, Inspect inspect, std::int64_t& credit, std::uint64_t& sent)
    {
        auto heads = std::string_view(queued);
        const auto limit = std::min(batch_size, bounds.max_queued_output_bytes);
        if (failed || rows.empty() || heads.empty() || heads.size() >= limit)
        {
            return false;
        }
        auto room = limit - heads.size();
        output.clear();
        // A single stream needs no staging once its own checks pass.
        auto& frames = headers_first && rows.size() == 1 ? queued : output;
        for (const auto& row : rows)
        {
            const auto [id, payload, window] = inspect(row);
            const auto count = static_cast<std::int64_t>(payload.size());
            if (payload.empty() || payload.size() > inline_body_limit || count > credit || count > window
                || sent - last_fair_service >= service_interval || room < 2 * frame_header_size
                || frame_header_size + payload.size() > room)
            {
                return false;
            }
            if constexpr (!headers_first)
            {
                const auto head = read_frame_header(heads);
                if (!head || head->type != headers || head->flags != flag_end_headers || head->stream_id != id
                    || head->length > heads.size() - frame_header_size)
                {
                    return false;
                }
                const auto prefix = frame_header_size + head->length;
                output.append(heads.substr(0, prefix));
                heads.remove_prefix(prefix);
            }
            write_frame(frames, data, flag_end_stream, id, payload);
            credit -= count;
            sent += payload.size();
            room -= frame_header_size + payload.size();
        }
        if constexpr (headers_first)
        {
            if (!output.empty())
            {
                queued.append(output);
            }
        }
        else
        {
            if (!heads.empty())
            {
                return false;
            }
            queued.swap(output);
        }
        return true;
    }

    // A batch of equal-priority short replies can retire in stream order.
    // Validate the entire turn before exposing any DATA. In particular an
    // incremental cursor ahead of the first stream can reorder this turn.
    // Plain, single-stream and prioritized writes retain HEADERS first.
    // Gathered TLS writes without priorities keep bodies next to their heads.
    template <bool headers_first>
    void batch_short_replies(std::string& output)
    {
        if (streams.empty())
        {
            return;
        }
        const auto first_priority = streams.begin()->second.priority;
        if (headers_first && first_priority.incremental
            && streams.begin()->first <= last_incremental[first_priority.urgency])
        {
            return;
        }
        const auto part = [&](const auto& row) -> short_body
        {
            const auto& [id, item] = row;
            if (!item.remote_closed || item.deferred || item.flow || item.split_body || item.has_trailers()
                || item.delivery.get())
            {
                return {};
            }
            if constexpr (headers_first)
            {
                if (item.priority.urgency != first_priority.urgency
                    || item.priority.incremental != first_priority.incremental
                    || item.buffered_body.size() != item.outgoing.size())
                {
                    return {};
                }
            }
            return {id, item.buffered_body, item.send_window};
        };
        auto credit = send_window;
        auto sent = data_bytes;
        if (!frame_short<headers_first>(streams, output, part, credit, sent))
        {
            return;
        }
        // No flow, observer or trailer needs a per-frame notification.
        // Each DATA is final, and no fairness turn fell inside this batch.
        // Preserve ordinary close events for handlers that need them.
        if constexpr (batch_retirement)
        {
            send_window = credit;
            data_bytes = sent;
            last_incremental[first_priority.urgency] = std::prev(streams.end())->first;
            streams.retire_all([&](stream& item) noexcept { events_.retire_buffered(item); });
        }
        else
        {
            for (auto remaining = streams.size(); remaining && !failed; --remaining)
            {
                const auto first = streams.begin();
                finish_data(first, body_status::end, first->second.buffered_body.size());
            }
        }
    }

    // After a complete short DATA, the next sibling at the same exact
    // priority wins the ordinary turn. For incremental streams its ID is
    // just beyond the new cursor. Recheck credit and stop at the next
    // fairness boundary. Never carry a choice through a provider call.
    stream_table::iterator next_short_reply(stream_table::iterator it, std::size_t limit)
    {
        const auto& item = it->second;
        const auto length = item.buffered_body.size();
        constexpr auto threshold = default_frame_size / 8;
        if (!length || length >= threshold || length > limit || item.flow || !item.remote_closed || item.delivery.get()
            || item.has_trailers() || std::cmp_less_equal(send_window, length)
            || std::cmp_less(item.send_window, length) || data_bytes - last_fair_service + length >= service_interval)
        {
            return streams.end();
        }
        const auto next = std::next(it);
        if (next != streams.end() && next->second.priority.urgency == item.priority.urgency
            && next->second.priority.incremental == item.priority.incremental
            && next->second.buffered_body.size() < threshold && writable(next->second))
        {
            return next;
        }
        return streams.end();
    }

    void produce(output_batch* batch)
    {
        starved = false;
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
            auto& head = item.client().pending_head;
            send_headers(id, head, item.provided ? flag_none : flag_end_stream);
            head.clear();
            item.local_closed = !item.provided;
        }
        // Grow only on observed bulk DATA from two streams in this turn.
        // Keep the selected stream and its frame limit. Never wait for another producer.
        auto budget = batch_size;
        if (batch)
        {
            batch->write_limit = budget;
        }
        std::int32_t bulk_stream = 0;
        std::size_t completed_short = 0;
        const bool can_extend = batch && batch->fit_data_to_write && batch->synchronous_write
                                && batch->inline_limit >= 2 * batch_size
                                && bounds.max_queued_output_bytes >= 2 * batch_size;
        // Only peer input can restore stream credit for buffered DATA.
        // Keep the last blocked node as the anchor while its successors
        // retire, then discard the hint before the next receive.
        auto blocked = streams.end();
        if (server && !failed && queued.size() + gathered_bytes < budget)
        {
            for (auto it = streams.begin(); it != streams.end(); ++it)
            {
                const auto& item = it->second;
                if (item.send_window > 0 || item.data_finished || item.deferred || item.buffered_body.empty())
                {
                    break;
                }
                blocked = it;
                starved = true;
            }
        }
        auto next = streams.end();
        while (!failed && queued.size() + gathered_bytes < budget)
        {
            const auto it = next != streams.end()
                                ? next
                                : choose_data(blocked == streams.end() ? streams.begin() : std::next(blocked));
            if (it == streams.end())
            {
                break;
            }
            std::size_t limit = default_frame_size;
            if (batch && batch->fit_data_to_write)
            {
                // The wire budget includes control frames and gathered bodies. Flow control counts payload
                // only. Leave a short tail unused rather than splitting off less data than another header.
                auto room = budget - queued.size() - gathered_bytes;
                // Qualify a second buffered stream on available flow credit
                // before a short batch tail clips its DATA below the threshold.
                if (budget == batch_size && bulk_stream && it->first != bulk_stream
                    && room < default_frame_size + frame_header_size
                    && it->second.buffered_body.size() >= default_frame_size / 2
                    && send_window >= default_frame_size / 2 && it->second.send_window >= default_frame_size / 2)
                {
                    budget = bulk_write_budget;
                    batch->write_limit = budget;
                    room += bulk_write_budget - batch_size;
                }
                if (room < frame_header_size || (room < 2 * frame_header_size && !it->second.data_finished))
                {
                    break;
                }
                limit = std::min(limit, room - frame_header_size);
            }
            const auto id = it->first;
            const auto before = data_bytes;
            // Only complete, gatherable shared bodies can count together
            // toward a bulk turn. Exclude inline fragments and split tails.
            constexpr auto threshold = default_frame_size / 2;
            const auto length = it->second.buffered_body.size();
            const bool shared = can_extend && budget == batch_size && !prioritized && length >= default_frame_size / 8
                                && length < threshold && it->second.split_body
                                && length == it->second.split_body->size();
            if constexpr (requires { requires Handler::stable_buffered_close; })
            {
                if (server && prioritized)
                {
                    next = next_short_reply(it, limit);
                }
            }
            produce_data(it, batch, limit);
            if (can_extend && budget == batch_size)
            {
                const auto sent = data_bytes - before;
                if (sent < threshold)
                {
                    if (!shared || sent != length)
                    {
                        continue;
                    }
                    completed_short += length;
                    if (completed_short < threshold)
                    {
                        continue;
                    }
                    completed_short = 0;
                }
                if (bulk_stream && id != bulk_stream)
                {
                    budget = bulk_write_budget;
                    batch->write_limit = budget;
                }
                bulk_stream = id;
            }
        }
    }

    void take_output(std::string& output, output_batch* batch, bool trim_idle)
    {
        for (const auto& [id, code] : std::exchange(local_resets, {}))
        {
            if (failed)
            {
                break;
            }
            if (!idle(id))
            {
                reset(id, code, code != cancel && code != internal_error && code != connect_error);
            }
            else
            {
                retire(id, code);
            }
        }
        for (const auto id : std::exchange(local_ends, {}))
        {
            retire(id, no_error);
        }
        if (server)
        {
            if (!prioritized && batch && batch->fit_data_to_write && streams.size() > 1)
            {
                batch_short_replies<false>(output);
            }
            else if constexpr (batch_retirement)
            {
                batch_short_replies<true>(output);
            }
        }
        // Shared files leave a small prefix of HEADERS and control frames
        // before DATA adds inline fragments. Reuse the completed TLS batch
        // for that growth instead of growing both alternating buffers. Leave
        // large prefixes in place and never move an outstanding write.
        if (batch && batch->fit_data_to_write && batch->synchronous_write && !streams.empty()
            && output.capacity() > default_frame_size / 4 && output.capacity() > queued.capacity()
            && queued.size() <= default_frame_size / 8)
        {
            output.assign(queued);
            queued.swap(output);
        }
        produce(batch);
        if (batch)
        {
            batch->payload_bytes = std::exchange(gathered_bytes, 0);
            if (failed)
            {
                batch->bodies.clear();
            }
        }
        output.clear();
        queued.swap(output);
        queued_control_frames = 0;
        if (trim_idle)
        {
            trim_scratch(output, default_frame_size);
        }
    }
};
} // namespace pace::http2::wire
