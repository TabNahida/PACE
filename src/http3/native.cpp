#include "http3/native.hpp"

#include "http/multiplex_fields.hpp"
#include "http/priority.hpp"
#include "http3/frame.hpp"
#include "http3/qpack.hpp"
#include "http3/stream_nodes.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace pace::http3::wire
{
namespace
{
constexpr std::uint64_t data_frame = 0, headers_frame = 1, settings_frame = 4, push_promise = 5, goaway_frame = 7,
                        max_push_id = 0xd, cancel_push = 3, priority_request = 0xf0700, priority_push = 0xf0701;
constexpr std::uint64_t control_stream = 0, push_stream = 1, encoder_stream = 2, decoder_stream = 3;
constexpr std::uint64_t qpack_capacity = 1, field_section_size = 6, qpack_blocked = 7, connect_protocol = 8;
constexpr std::size_t data_chunk_size = 16384;
constexpr std::size_t fair_interval = std::size_t{64} * 1024;

bool reserved_frame(std::uint64_t type)
{
    return type == 2 || type == 6 || type == 8 || type == 9;
}

std::uint64_t identifier(std::string_view& bytes)
{
    std::uint64_t value = 0;
    if (!read_varint(bytes, value))
    {
        throw connection_error(frame_error, "HTTP/3 frame lacks an identifier");
    }
    return value;
}

void setting(std::string& bytes, std::uint64_t id, std::uint64_t value)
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
    bool priority_update = false, tunnel = false;
    http::priority_parameters priority;
};

// A short HEADERS frame and the following DATA prefix fit in the stream record. A longer
// field section or a sequence of informational responses spills into one owned string.
struct output_framing
{
    std::string overflow;
    std::array<char, 64> local{};
    std::size_t used = 0;

    std::string_view bytes() const noexcept
    {
        return used ? std::string_view(local.data(), used) : std::string_view(overflow);
    }

    void append(std::string_view part)
    {
        if (overflow.empty() && part.size() <= local.size() - used)
        {
            std::ranges::copy(part, local.begin() + static_cast<std::ptrdiff_t>(used));
            used += part.size();
            return;
        }
        if (used)
        {
            overflow.assign(local.data(), used);
            used = 0;
        }
        overflow.append(part);
    }

    void clear() noexcept
    {
        used = 0;
        overflow.clear();
    }
};

struct output_stream
{
    output_framing framing;
    std::string_view body;
    std::size_t offset = 0, body_frame_remaining = 0;
    const http::header_map* trailers = nullptr;
    std::size_t last_service = 0;
    bool needs_body = false, fin = false, deferred = false, blocked = false, head_pending = false, notify = false;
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

} // namespace

void decoded_request::add(std::string_view name, std::string_view value, bool never_index)
{
    ++count;
    bytes += name.size() + value.size() + 32;
    if (!name.starts_with(':'))
    {
        fields.push_back({std::string(name), std::string(value), never_index});
        return;
    }
    const auto index = pseudo_index(name);
    if (!fields.empty() || index >= pseudo.size() || (seen & (1U << index))
        || !http::multiplex_fields::valid_field_value(value))
    {
        // Finish decompressing and acknowledging the section before reporting an HTTP message error.
        invalid = true;
        return;
    }
    seen |= 1U << index;
    pseudo[index] = value;
    if (name == ":authority")
    {
        never_index_host = never_index;
    }
}

struct engine::state
{
    bool server;
    limits bounds;
    bool datagrams_enabled;
    void* user;
    callbacks cb;
    qpack compression;
    response_head last_head;
    std::string last_head_frame;
    std::size_t last_head_size = 0;

    stream_nodes wire_nodes, scheduler_nodes;
    stream_map<stream_id, wire_stream> streams{stream_map<stream_id, wire_stream>::allocator_type{wire_nodes}};
    stream_map<stream_id, wire_stream*> sendable{stream_map<stream_id, wire_stream*>::allocator_type{scheduler_nodes}};
    std::map<stream_id, http::priority_parameters> priorities;
    std::array<stream_id, 3> local{-1, -1, -1}, peer{-1, -1, -1};
    std::string control_output, encoder_output, decoder_output;
    std::optional<std::uint64_t> peer_goaway, sent_goaway, push_limit;
    std::uint64_t peer_field_limit = max_varint, bidi_limit = 64;
    stream_id next_request = 0;
    bool got_settings = false, connect = false, peer_datagrams = false, prioritized = false;
    std::size_t blocked_count = 0, blocked_bytes = 0;
    std::size_t clock = 0, sent_body_bytes = 0, fair_at = 0;
    std::array<stream_id, 8> last_incremental{};

    state(bool is_server, limits value, void* context, callbacks events, bool datagrams)
        : server(is_server)
        , bounds(value)
        , datagrams_enabled(datagrams)
        , user(context)
        , cb(events)
        , compression(value.max_dynamic_table_bytes)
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

    void bind(const std::array<stream_id, 3>& ids)
    {
        local = ids;
        write_varint(control_output, control_stream);
        write_varint(encoder_output, encoder_stream);
        write_varint(decoder_output, decoder_stream);
        std::string settings;
        setting(settings, field_section_size, bounds.max_header_bytes);
        setting(settings, qpack_capacity, bounds.max_dynamic_table_bytes);
        setting(
            settings,
            qpack_blocked,
            bounds.max_qpack_blocked_bytes ? std::min(bounds.max_qpack_blocked_streams, bounds.max_concurrent_streams)
                                           : 0
        );
        if (server)
        {
            setting(settings, connect_protocol, 1);
        }
        if (datagrams_enabled)
        {
            setting(settings, datagram_setting, 1);
        }
        append_frame(control_output, settings_frame, settings);
        check_control_output();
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
            found->second.input.priority = http::parse_priority(payload);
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
        else
        {
            return;
        }
        prioritized = true;
    }

    void control(std::uint64_t type, std::string_view payload)
    {
        if (type == settings_frame)
        {
            settings(payload);
        }
        else if (type == priority_request || type == priority_push)
        {
            priority(type, payload);
        }
        else
        {
            const auto id = identifier(payload);
            if (!payload.empty())
            {
                throw connection_error(frame_error, "HTTP/3 trailing control frame bytes");
            }
            if (type == goaway_frame)
            {
                if ((!server && (id & 3) != 0) || (peer_goaway && id > *peer_goaway))
                {
                    throw connection_error(id_error, "HTTP/3 invalid GOAWAY identifier");
                }
                peer_goaway = id;
                cb.goaway(user, static_cast<stream_id>(id));
            }
            else if (type == max_push_id)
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

    void decode_fields(stream_id id, input_stream& stream, std::string_view block, qpack::prefix prefix)
    {
        try
        {
            if (server && !stream.got_head && cb.request)
            {
                decoded_request head;
                compression.decode(
                    block,
                    prefix,
                    bounds.max_header_bytes,
                    bounds.max_header_fields,
                    &head,
                    [](void* context, std::string_view name, std::string_view value, bool never_index)
                    { static_cast<decoded_request*>(context)->add(name, value, never_index); }
                );
                compression.acknowledge(static_cast<std::uint64_t>(id), prefix.required, decoder_output);
                check_control_output();
                if (!stream.priority_update)
                {
                    for (const auto& field : head.fields)
                    {
                        if (field.name == "priority")
                        {
                            stream.priority = http::parse_priority(field.value);
                            prioritized = true;
                        }
                    }
                }
                cb.request(user, id, head);
                stream.got_head = true;
                return;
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
                            stream.priority = http::parse_priority(field.value);
                            prioritized = true;
                        }
                        informational = !server && field.value.starts_with('1');
                    }
                }
            }
            cb.headers(user, id, std::move(fields), stream.got_head);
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

    void reject(stream_id id, input_stream& stream, std::uint64_t code)
    {
        stream.rejected = true;
        cb.reset(user, id, code);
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
                decode_fields(id, stream, payload, prefix);
                cb.credit(user, id, read_frames(id, stream, rest, stream.fin_while_blocked));
            }
            catch (const stream_error& error)
            {
                reject(id, stream, error.code);
            }
        }
    }

    std::size_t instructions(input_stream& stream, std::string_view bytes, bool fin)
    {
        const bool encoder = stream.type == encoder_stream;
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

    std::size_t read_frames(stream_id id, input_stream& stream, std::string_view bytes, bool fin)
    {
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
                withheld += length - cb.data(user, id, part);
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
                    decode_fields(id, stream, block, prefix);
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
            cb.end(user, id);
        }
        return size - withheld;
    }

    std::size_t read(stream_id id, std::string_view bytes, bool fin)
    {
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
            const auto consumed = size - bytes.size();
            if (*stream.type >= encoder_stream)
            {
                return *stream.type <= decoder_stream ? consumed + instructions(stream, bytes, fin) : size;
            }
            return consumed + read_frames(id, stream, bytes, fin);
        }
        if (!server && !record.has_output)
        {
            throw connection_error(stream_creation_error, "HTTP/3 unexpected bidirectional stream");
        }
        if (auto priority = priorities.extract(id))
        {
            stream.priority = priority.mapped();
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

    void queue_head(stream_id id, std::string_view frame, bool has_body)
    {
        auto& stream = streams[id];
        auto& output = stream.send();
        output.framing.append(frame);
        output.head_pending = true;
        output.needs_body = has_body;
        output.fin = !has_body;
        sendable.try_emplace(id, &stream);
    }

    auto choose()
    {
        if (sendable.empty())
        {
            return sendable.end();
        }
        const bool fair = sent_body_bytes - fair_at >= fair_interval;
        auto best = sendable.begin();
        if (!fair && !prioritized)
        {
            return best;
        }
        for (auto next = std::next(best); next != sendable.end(); ++next)
        {
            if (fair)
            {
                if (next->second->output.last_service < best->second->output.last_service)
                {
                    best = next;
                }
                continue;
            }
            const auto current = best->second->input.priority;
            const auto candidate = next->second->input.priority;
            if (candidate.urgency < current.urgency
                || (candidate.urgency == current.urgency && current.incremental
                    && (!candidate.incremental
                        || (best->first <= last_incremental[current.urgency]
                            && next->first > last_incremental[current.urgency]))))
            {
                best = next;
            }
        }
        return best;
    }

    void prepare_body(stream_id id, output_stream& item)
    {
        const auto chunk = cb.body(user, id);
        if (chunk.bytes.empty() && !chunk.fin)
        {
            item.deferred = true;
            return;
        }
        item.body = chunk.bytes;
        item.notify = chunk.notify_consumed;
        item.trailers = chunk.trailers;
        item.needs_body = !chunk.fin;
        item.fin = chunk.fin && !item.trailers;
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
};

engine::engine(bool server, limits bounds, void* user, callbacks events, bool datagrams)
    : state_(std::make_unique<state>(server, bounds, user, events, datagrams))
{
}

engine::~engine() = default;

void engine::bind(const std::array<stream_id, 3>& ids)
{
    state_->bind(ids);
}

void engine::submit_informational(stream_id id, const http::header_map& fields)
{
    try
    {
        auto& stream = state_->streams[id];
        stream.send().framing.append(state_->headers(id, fields));
        state_->sendable.try_emplace(id, &stream);
    }
    catch (const stream_error& error)
    {
        state_->cb.reset(state_->user, id, error.code);
    }
}

void engine::submit(stream_id id, const http::header_map& fields, bool has_body)
{
    try
    {
        state_->queue_head(id, state_->headers(id, fields), has_body);
    }
    catch (const stream_error& error)
    {
        state_->cb.reset(state_->user, id, error.code);
    }
}

http::header_map response_head::fields() const
{
    http::header_map result{{":status", std::to_string(status)}};
    if (length)
    {
        result.push_back({"content-length", std::to_string(*length)});
    }
    if (date.front() != 0)
    {
        result.push_back({"date", std::string(date.data(), date.size())});
    }
    if (!content_type.empty())
    {
        result.push_back({"content-type", content_type});
    }
    return result;
}

void engine::submit_generated(stream_id id, const response_head& head, bool has_body)
{
    if (head == state_->last_head && !state_->last_head_frame.empty())
    {
        // SETTINGS can arrive after the first response.
        if (state_->last_head_size > state_->peer_field_limit)
        {
            state_->cb.reset(state_->user, id, request_cancelled);
            return;
        }
        state_->queue_head(id, state_->last_head_frame, has_body);
        return;
    }
    if (head.content_type.size() > state_->bounds.max_header_bytes)
    {
        throw std::invalid_argument("HTTP/3 outbound header limit");
    }
    const auto fields = head.fields();
    const auto size = state::field_size(fields);
    if (size > state_->bounds.max_header_bytes || fields.size() > state_->bounds.max_header_fields)
    {
        throw std::invalid_argument("HTTP/3 outbound header limit");
    }
    try
    {
        auto frame = state_->headers(id, fields, size);
        state_->queue_head(id, frame, has_body);
        // QPACK only considers long values for dynamic insertion. Keep one short generated head per connection.
        if (std::ranges::all_of(
                fields,
                [](const auto& field) { return field.value.size() < qpack::min_dynamic_value_size; }
            ))
        {
            state_->last_head = head;
            state_->last_head_size = size;
            state_->last_head_frame = std::move(frame);
        }
    }
    catch (const stream_error& error)
    {
        state_->cb.reset(state_->user, id, error.code);
    }
}

void engine::submit_goaway(stream_id first_refused)
{
    const auto id = static_cast<std::uint64_t>(first_refused);
    if (state_->sent_goaway && id >= *state_->sent_goaway)
    {
        return;
    }
    std::string bytes;
    write_varint(bytes, id);
    append_frame(state_->control_output, goaway_frame, bytes);
    state_->sent_goaway = id;
    state_->check_control_output();
}

void engine::submit_priority(stream_id id, std::string_view priority)
{
    std::string bytes;
    write_varint(bytes, static_cast<std::uint64_t>(id));
    bytes.append(priority);
    append_frame(state_->control_output, priority_request, bytes);
    state_->check_control_output();
}

bool engine::settings_received() const noexcept
{
    return state_->got_settings;
}

bool engine::extended_connect() const noexcept
{
    return state_->connect;
}

bool engine::datagrams() const noexcept
{
    return state_->datagrams_enabled && state_->peer_datagrams;
}

bool engine::blocked_input(stream_id id) const
{
    if (!state_->blocked_count)
    {
        return false;
    }
    const auto found = state_->streams.find(id);
    return found != state_->streams.end() && found->second.input.blocked_prefix.has_value();
}

void engine::stop_output(stream_id id)
{
    auto& output = state_->streams.at(id).send();
    output = {};
    output.blocked = true;
    state_->sendable.erase(id);
}

void engine::peer_bidi_limit(std::uint64_t limit)
{
    state_->bidi_limit = limit;
    state_->priorities.erase(state_->priorities.begin(), state_->priorities.lower_bound(state_->next_request));
}

void engine::open_request(stream_id id)
{
    state_->next_request = std::max(state_->next_request, id + 4);
    if (auto priority = state_->priorities.extract(id))
    {
        auto& stream = state_->streams[id].receive();
        stream.priority = priority.mapped();
        stream.priority_update = true;
    }
}

void engine::establish_tunnel(stream_id id)
{
    state_->streams[id].receive().tunnel = true;
}

void engine::peer_reset(stream_id id)
{
    if (std::ranges::find(state_->peer, id) != state_->peer.end()
        || std::ranges::find(state_->local, id) != state_->local.end())
    {
        throw connection_error(closed_critical_stream, "HTTP/3 reset critical stream");
    }
}

void engine::close(stream_id id, std::uint64_t code)
{
    state_->sendable.erase(id);
    if (auto removed = state_->streams.extract(id); removed && removed.mapped().input.blocked_prefix)
    {
        --state_->blocked_count;
        state_->blocked_bytes -= removed.mapped().input.payload.size() + removed.mapped().input.after_blocked.size();
    }
    state_->priorities.erase(id);
    if (code != no_error && (id & 2) == 0)
    {
        state_->compression.cancel(static_cast<std::uint64_t>(id), state_->decoder_output);
        state_->check_control_output();
    }
}

std::size_t engine::read(stream_id id, std::string_view bytes, bool fin)
{
    try
    {
        return state_->read(id, bytes, fin);
    }
    catch (const qpack::error& error)
    {
        throw connection_error(static_cast<std::uint64_t>(error.code), error.what());
    }
}

output engine::write()
{
    for (const auto id : state_->local)
    {
        auto* bytes = state_->control_buffer(id);
        if (bytes && !bytes->empty() && !state_->streams[id].send().blocked)
        {
            return {{*bytes}, id, false};
        }
    }
    while (true)
    {
        auto it = state_->choose();
        if (it == state_->sendable.end())
        {
            return {};
        }
        const auto id = it->first;
        auto& item = it->second->output;
        try
        {
            if (item.framing.bytes().empty() && item.body.empty() && item.trailers)
            {
                item.framing.overflow = state_->headers(id, *std::exchange(item.trailers, nullptr));
                item.fin = true;
            }
            if ((item.head_pending || item.framing.bytes().empty()) && item.body.empty() && item.needs_body
                && !item.deferred)
            {
                state_->prepare_body(id, item);
            }
            item.head_pending = false;
            if (item.deferred && item.framing.bytes().empty())
            {
                state_->sendable.erase(id);
                continue;
            }
            if (!item.body.empty() && !item.body_frame_remaining)
            {
                item.body_frame_remaining = std::min(item.body.size(), data_chunk_size);
                std::string prefix;
                write_varint(prefix, data_frame);
                write_varint(prefix, item.body_frame_remaining);
                item.framing.append(prefix);
            }
            if (item.framing.bytes().empty() && item.body.empty() && item.trailers)
            {
                continue;
            }
            const auto count = item.body_frame_remaining;
            return {
                {item.framing.bytes().substr(item.offset), item.body.substr(0, count)},
                id,
                item.fin && count == item.body.size()
            };
        }
        catch (const stream_error& error)
        {
            item.deferred = true;
            state_->sendable.erase(id);
            state_->cb.reset(state_->user, id, error.code);
        }
    }
}

void engine::advance(stream_id id, std::size_t count)
{
    if (auto* bytes = state_->control_buffer(id))
    {
        if (id == state_->local[1])
        {
            state_->compression.advance_encoder(count);
        }
        bytes->erase(0, count);
        return;
    }
    auto& stream = state_->streams.at(id);
    auto& item = stream.output;
    const auto framing = std::min(count, item.framing.bytes().size() - item.offset);
    item.offset += framing;
    if (item.offset == item.framing.bytes().size())
    {
        item.framing.clear();
        item.offset = 0;
    }
    const auto body = count - framing;
    item.body.remove_prefix(body);
    item.body_frame_remaining -= body;
    if (body)
    {
        item.last_service = ++state_->clock;
        if (state_->sent_body_bytes - state_->fair_at >= fair_interval)
        {
            state_->fair_at = state_->sent_body_bytes;
        }
        state_->sent_body_bytes += body;
        if (stream.has_input)
        {
            const auto priority = stream.input.priority;
            state_->last_incremental[priority.urgency] = id;
        }
        if (item.notify)
        {
            state_->cb.consumed_output(state_->user, id, body);
        }
    }
}

void engine::resume(stream_id id)
{
    if (auto found = state_->streams.find(id); found != state_->streams.end() && found->second.has_output)
    {
        auto& stream = found->second;
        stream.output.deferred = false;
        if (!stream.output.blocked)
        {
            state_->sendable.try_emplace(id, &stream);
        }
    }
}

void engine::block(stream_id id, bool blocked)
{
    auto& stream = state_->streams[id];
    auto& item = stream.send();
    item.blocked = blocked;
    if (blocked)
    {
        state_->sendable.erase(id);
    }
    else if ((id & 2) == 0 && (!item.deferred || !item.framing.bytes().empty()))
    {
        state_->sendable.try_emplace(id, &stream);
    }
}

bool engine::control_pending() const
{
    return !state_->control_output.empty() || !state_->encoder_output.empty() || !state_->decoder_output.empty();
}
} // namespace pace::http3::wire
