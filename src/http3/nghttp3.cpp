#include "http3/backend.hpp"
#include "http3/frame.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

#include <nghttp3/nghttp3.h>
#include <openssl/rand.h>

namespace pace::http3::wire
{
namespace
{
void check(nghttp3_ssize result)
{
    if (result < 0)
    {
        const auto error = static_cast<int>(result);
        throw connection_error(nghttp3_err_infer_quic_app_error_code(error), nghttp3_strerror(error));
    }
}

std::vector<nghttp3_nv> wire_headers(const http::header_map& headers)
{
    std::vector<nghttp3_nv> result;
    result.reserve(headers.size());
    for (const auto& h : headers)
    {
        result.push_back(
            {reinterpret_cast<std::uint8_t*>(const_cast<char*>(h.name.data())),
             reinterpret_cast<std::uint8_t*>(const_cast<char*>(h.value.data())),
             h.name.size(),
             h.value.size(),
             static_cast<std::uint8_t>(h.never_index ? NGHTTP3_NV_FLAG_NEVER_INDEX : NGHTTP3_NV_FLAG_NONE)}
        );
    }
    return result;
}

constexpr std::size_t fair_interval = std::size_t{64} * 1024;
constexpr std::size_t write_slice = std::size_t{16} * 1024;
constexpr std::uint64_t cancel_push = 3;
constexpr std::uint64_t settings_frame = 4;
constexpr std::uint64_t max_push_id = 0xd;

struct incoming_uni
{
    std::optional<std::uint64_t> type;
    std::string prefix, control_payload;
    std::uint64_t remaining = 0, control_type = 0;
    bool settings = false;
};

struct section
{
    http::header_map fields;
    std::size_t bytes = 0;
};
} // namespace

struct engine::state
{
    nghttp3_conn* native = nullptr;
    void* user;
    callbacks cb;
    limits bounds;
    bool server;
    bool connect = false, peer_datagrams = false, draining = false, got_settings = false;
    std::size_t consumed_data = 0, priority_bytes = 0;
    std::exception_ptr failure;
    std::map<stream_id, section> sections{};
    std::map<stream_id, std::size_t> last_service;
    std::set<stream_id> tunnels;
    std::size_t service_clock = 0, bytes_since_turn = 0;
    std::optional<std::uint64_t> push_limit;
    std::uint64_t bidi_limit = 0;
    std::map<stream_id, incoming_uni> stream_types{};
    std::array<stream_id, 3> local{-1, -1, -1};
    std::array<stream_id, 3> peer{-1, -1, -1};

    state(bool is_server, limits value, void* context, callbacks events)
        : user(context)
        , cb(events)
        , bounds(value)
        , server(is_server)
    {
        nghttp3_callbacks callbacks{};
        callbacks.begin_headers = begin;
        callbacks.begin_trailers = begin_trailers;
        callbacks.recv_header = callbacks.recv_trailer = field;
        callbacks.end_headers = end_section<false>;
        callbacks.end_trailers = end_section<true>;
        callbacks.recv_data = data;
        callbacks.end_stream = end;
        callbacks.acked_stream_data = acknowledged;
        callbacks.stop_sending = callbacks.reset_stream = reset;
        callbacks.deferred_consume = credit;
        callbacks.shutdown = goaway;
        callbacks.recv_settings2 = settings;
        callbacks.rand = [](uint8_t* bytes, size_t length)
        {
            if (RAND_bytes(bytes, static_cast<int>(length)) != 1)
            {
                std::terminate();
            }
        };
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = bounds.max_header_bytes;
        // nghttp3 counts queued inserts before QUIC accepts them, so keep QPACK
        // static in both directions on this backend.
        settings.qpack_max_dtable_capacity = 0;
        settings.qpack_encoder_max_dtable_capacity = 0;
        settings.qpack_blocked_streams = 0;
        settings.h3_datagram = static_cast<std::uint8_t>(bounds.enable_datagrams);
        settings.enable_connect_protocol = static_cast<std::uint8_t>(server);
        check(
            server ? nghttp3_conn_server_new(&native, &callbacks, &settings, nullptr, this)
                   : nghttp3_conn_client_new(&native, &callbacks, &settings, nullptr, this)
        );
        nghttp3_conn_set_max_concurrent_streams(native, bounds.max_concurrent_streams + 16);
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    ~state()
    {
        nghttp3_conn_del(native);
    }

    template <class Function>
    static int callback(void* pointer, Function&& invoke) noexcept
    {
        auto& self = *static_cast<state*>(pointer);
        try
        {
            invoke(self);
            return 0;
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    template <class Function>
    static int request_callback(void* pointer, stream_id id, Function&& invoke) noexcept
    {
        return callback(
            pointer,
            [&](state& self)
            {
                try
                {
                    invoke(self);
                }
                catch (const stream_error& error)
                {
                    self.cb.reset(self.user, id, error.code);
                }
            }
        );
    }

    void checked(nghttp3_ssize result)
    {
        if (failure)
        {
            std::rethrow_exception(std::exchange(failure, {}));
        }
        check(result);
    }

    static int begin(nghttp3_conn*, stream_id id, void* pointer, void*)
    {
        return callback(pointer, [&](state& self) { self.sections[id] = {}; });
    }

    static int begin_trailers(nghttp3_conn*, stream_id id, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](state& self)
            {
                if (self.tunnels.contains(id))
                {
                    throw connection_error(frame_unexpected, "HTTP/3 HEADERS in CONNECT tunnel");
                }
                self.sections[id] = {};
            }
        );
    }

    static int field(
        nghttp3_conn*,
        stream_id id,
        std::int32_t,
        nghttp3_rcbuf* name,
        nghttp3_rcbuf* value,
        std::uint8_t flags,
        void* pointer,
        void*
    )
    {
        return callback(
            pointer,
            [&](state& self)
            {
                auto& section = self.sections.at(id);
                const auto key = nghttp3_rcbuf_get_buf(name);
                const auto text = nghttp3_rcbuf_get_buf(value);
                if (section.fields.size() == self.bounds.max_header_fields
                    || self.bounds.max_header_bytes - section.bytes < 32
                    || key.len > self.bounds.max_header_bytes - section.bytes - 32
                    || text.len > self.bounds.max_header_bytes - section.bytes - 32 - key.len)
                {
                    throw stream_error{excessive_load};
                }
                section.bytes += 32 + key.len + text.len;
                section.fields.push_back(
                    {{reinterpret_cast<const char*>(key.base), key.len},
                     {reinterpret_cast<const char*>(text.base), text.len},
                     (flags & NGHTTP3_NV_FLAG_NEVER_INDEX) != 0}
                );
            }
        );
    }

    template <bool trailers>
    static int end_section(nghttp3_conn*, stream_id id, int, void* pointer, void*)
    {
        return request_callback(
            pointer,
            id,
            [&](state& self)
            {
                auto section = self.sections.extract(id);
                self.cb.headers(self.user, id, std::move(section.mapped().fields), trailers);
            }
        );
    }

    static int data(nghttp3_conn*, stream_id id, const uint8_t* bytes, size_t size, void* pointer, void*)
    {
        return request_callback(
            pointer,
            id,
            [&](state& self)
            { self.consumed_data += self.cb.data(self.user, id, {reinterpret_cast<const char*>(bytes), size}); }
        );
    }

    static int end(nghttp3_conn*, stream_id id, void* pointer, void*)
    {
        return request_callback(pointer, id, [&](state& self) { self.cb.end(self.user, id); });
    }

    static int acknowledged(nghttp3_conn*, stream_id id, uint64_t count, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](state& self) { self.cb.consumed_output(self.user, id, static_cast<std::size_t>(count)); }
        );
    }

    static int reset(nghttp3_conn*, stream_id id, uint64_t code, void* pointer, void*)
    {
        return callback(pointer, [&](state& self) { self.cb.reset(self.user, id, code); });
    }

    static int credit(nghttp3_conn*, stream_id id, size_t consumed, void* pointer, void*)
    {
        return callback(pointer, [&](state& self) { self.cb.credit(self.user, id, consumed); });
    }

    static int goaway(nghttp3_conn*, stream_id id, void* pointer)
    {
        return callback(pointer, [&](state& self) { self.cb.goaway(self.user, id); });
    }

    static int settings(nghttp3_conn*, const nghttp3_proto_settings* settings, void* pointer)
    {
        auto& self = *static_cast<state*>(pointer);
        self.got_settings = true;
        self.connect = settings->enable_connect_protocol != 0;
        self.peer_datagrams = settings->h3_datagram != 0;
        return 0;
    }

    static nghttp3_ssize provide(
        nghttp3_conn* conn,
        stream_id id,
        nghttp3_vec* vec,
        size_t count,
        uint32_t* flags,
        void* pointer,
        void*
    ) noexcept
    {
        auto& self = *static_cast<state*>(pointer);
        try
        {
            if (!count)
            {
                return 0;
            }
            const auto chunk = self.cb.body(self.user, id);
            if (chunk.fin)
            {
                *flags |= NGHTTP3_DATA_FLAG_EOF;
                if (chunk.trailers)
                {
                    *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
                    const auto trailers = wire_headers(*chunk.trailers);
                    check(nghttp3_conn_submit_trailers(conn, id, trailers.data(), trailers.size()));
                }
            }
            if (chunk.bytes.empty())
            {
                return chunk.fin ? 0 : NGHTTP3_ERR_WOULDBLOCK;
            }
            vec[0] = {reinterpret_cast<uint8_t*>(const_cast<char*>(chunk.bytes.data())), chunk.bytes.size()};
            return 1;
        }
        catch (const stream_error& error)
        {
            self.cb.reset(self.user, id, error.code);
            return NGHTTP3_ERR_WOULDBLOCK;
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    void validate_control_payload(incoming_uni& stream)
    {
        std::string_view payload(stream.control_payload);
        if (stream.control_type == settings_frame)
        {
            std::set<std::uint64_t> ids;
            while (!payload.empty())
            {
                std::uint64_t id = 0;
                std::uint64_t value = 0;
                if (!read_varint(payload, id) || !read_varint(payload, value))
                {
                    throw connection_error(frame_error, "HTTP/3 truncated setting");
                }
                if (id == datagram_setting && value > 1)
                {
                    throw connection_error(settings_error, "HTTP/3 invalid DATAGRAM setting");
                }
                if (!ids.insert(id).second)
                {
                    throw connection_error(settings_error, "HTTP/3 duplicate setting");
                }
            }
        }
        else
        {
            std::uint64_t push = 0;
            if (!read_varint(payload, push) || !payload.empty())
            {
                throw connection_error(frame_error, "HTTP/3 invalid MAX_PUSH_ID payload");
            }
            if (push_limit && push < *push_limit)
            {
                throw connection_error(id_error, "HTTP/3 decreasing MAX_PUSH_ID");
            }
            push_limit = push;
        }
        std::string{}.swap(stream.control_payload);
    }

    bool inspect_unidirectional(stream_id id, std::string_view bytes)
    {
        if ((id & 2) == 0)
        {
            return true;
        }
        auto& stream = stream_types[id];
        if (!stream.type.has_value())
        {
            std::uint64_t type = 0;
            if (!parse_header(bytes, stream.prefix, type, read_varint, 8))
            {
                return true;
            }
            stream.type = type;
            if (type == 1)
            {
                throw connection_error(server ? stream_creation_error : id_error, "HTTP/3 unpermitted push stream");
            }
            if (type == 0 || type == 2 || type == 3)
            {
                auto& previous = peer[type == 0 ? 0 : static_cast<std::size_t>(type - 1)];
                if (previous >= 0)
                {
                    throw connection_error(stream_creation_error, "HTTP/3 duplicate critical stream");
                }
                previous = id;
            }
        }
        if (stream.type.value_or(max_varint) == 0)
        {
            while (!bytes.empty())
            {
                if (!stream.remaining)
                {
                    frame_header frame;
                    if (!parse_header(bytes, stream.prefix, frame, read_frame_header, 16))
                    {
                        break;
                    }
                    const auto type = frame.type;
                    if (!stream.settings && type != settings_frame)
                    {
                        throw connection_error(missing_settings, "HTTP/3 expected SETTINGS first");
                    }
                    if (stream.settings && type == settings_frame)
                    {
                        throw connection_error(frame_unexpected, "HTTP/3 duplicate SETTINGS frame");
                    }
                    stream.settings = true;
                    if ((type == cancel_push || type == settings_frame || type == 7 || type == max_push_id
                         || type == 0xf0700 || type == 0xf0701)
                        && frame.length > bounds.max_control_bytes)
                    {
                        throw connection_error(excessive_load, "HTTP/3 control frame limit");
                    }
                    if (type == cancel_push)
                    {
                        if (!frame.length || frame.length > 8)
                        {
                            throw connection_error(frame_error, "HTTP/3 invalid CANCEL_PUSH length");
                        }
                        throw connection_error(id_error, "HTTP/3 CANCEL_PUSH for unpermitted push");
                    }
                    if (server && type == max_push_id && (!frame.length || frame.length > 8))
                    {
                        throw connection_error(frame_error, "HTTP/3 invalid MAX_PUSH_ID length");
                    }
                    stream.control_type = type;
                    stream.remaining = frame.length;
                }
                const auto skip = static_cast<std::size_t>(std::min<std::uint64_t>(stream.remaining, bytes.size()));
                const bool inspect =
                    stream.control_type == settings_frame || (server && stream.control_type == max_push_id);
                if (inspect)
                {
                    stream.control_payload.append(bytes.substr(0, skip));
                }
                bytes.remove_prefix(skip);
                stream.remaining -= skip;
                if (inspect && !stream.remaining)
                {
                    validate_control_payload(stream);
                }
            }
        }
        // HTTP/3 reserves all other unidirectional types for extensions.
        return stream.type.value_or(max_varint) <= 3;
    }
};

engine::engine(bool server, limits bounds, void* user, callbacks events)
    : state_(std::make_unique<state>(server, bounds, user, events))
{
}

engine::~engine() = default;

void engine::bind(const std::array<stream_id, 3>& ids)
{
    state_->local = ids;
    check(nghttp3_conn_bind_control_stream(state_->native, ids[0]));
    check(nghttp3_conn_bind_qpack_streams(state_->native, ids[1], ids[2]));
}

void engine::submit(stream_id id, const http::header_map& headers, bool has_body)
{
    if (state_->server)
    {
        state_->last_service.try_emplace(id, 0);
    }
    const auto fields = wire_headers(headers);
    const nghttp3_data_reader reader{state::provide};
    state_->checked(
        state_->server ? nghttp3_conn_submit_response(
                             state_->native,
                             id,
                             fields.data(),
                             fields.size(),
                             has_body ? &reader : nullptr
                         )
                       : nghttp3_conn_submit_request(
                             state_->native,
                             id,
                             fields.data(),
                             fields.size(),
                             has_body ? &reader : nullptr,
                             nullptr
                         )
    );
}

void engine::submit_goaway(stream_id)
{
    if (!std::exchange(state_->draining, true))
    {
        state_->checked(nghttp3_conn_shutdown(state_->native));
    }
}

void engine::submit_priority(stream_id id, std::string_view priority)
{
    if (priority.size() + 24 > state_->bounds.max_control_bytes - state_->priority_bytes)
    {
        return; // The initial priority is also sent in the request's field section.
    }
    state_->priority_bytes += priority.size() + 24;
    state_->checked(nghttp3_conn_set_client_stream_priority(
        state_->native,
        id,
        reinterpret_cast<const std::uint8_t*>(priority.data()),
        priority.size()
    ));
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
    return state_->bounds.enable_datagrams && state_->peer_datagrams;
}

bool engine::blocked_input(stream_id) const
{
    return false;
}

void engine::stop_output(stream_id id)
{
    nghttp3_conn_shutdown_stream_write(state_->native, id);
}

void engine::peer_bidi_limit(std::uint64_t limit)
{
    if (limit > state_->bidi_limit)
    {
        state_->bidi_limit = limit;
        nghttp3_conn_set_max_client_streams_bidi(state_->native, limit);
    }
}

void engine::open_request(stream_id)
{
}

void engine::establish_tunnel(stream_id id)
{
    state_->tunnels.insert(id);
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
    state_->sections.erase(id);
    state_->last_service.erase(id);
    state_->tunnels.erase(id);
    state_->stream_types.erase(id);
    const auto result = nghttp3_conn_close_stream(state_->native, id, code);
    if (result != NGHTTP3_ERR_STREAM_NOT_FOUND)
    {
        state_->checked(result);
    }
}

std::size_t engine::read(stream_id id, std::string_view bytes, bool fin)
{
    if (!state_->inspect_unidirectional(id, bytes))
    {
        return bytes.size();
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    state_->consumed_data = 0;
    const auto result = nghttp3_conn_read_stream2(
        state_->native,
        id,
        reinterpret_cast<const uint8_t*>(bytes.data()),
        bytes.size(),
        static_cast<int>(fin),
        static_cast<nghttp3_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count())
    );
    if (state_->failure)
    {
        try
        {
            state_->checked(result);
        }
        catch (const stream_error& error)
        {
            state_->cb.reset(state_->user, id, error.code);
            return 0;
        }
    }
    if ((id & 2) == 0
        && (result == NGHTTP3_ERR_MALFORMED_HTTP_HEADER || result == NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING))
    {
        // These errors come from processing a single request's HTTP fields or content length.
        state_->cb.reset(state_->user, id, message_error);
        return 0;
    }
    state_->checked(result);
    return static_cast<std::size_t>(result) + state_->consumed_data;
}

output engine::write()
{
    std::array<nghttp3_vec, 16> vectors{};
    output result;
    int fin = 0;
    std::vector<stream_id> deferred;
    if (state_->bytes_since_turn >= fair_interval)
    {
        const auto writable = [&](stream_id id) { return nghttp3_conn_is_stream_writable2(state_->native, id); };
        auto oldest = state_->last_service.end();
        for (auto it = state_->last_service.begin(); it != state_->last_service.end(); ++it)
        {
            if ((oldest == state_->last_service.end() || it->second < oldest->second) && writable(it->first))
            {
                oldest = it;
            }
        }
        if (oldest != state_->last_service.end())
        {
            for (const auto& [id, service] : state_->last_service)
            {
                if (id != oldest->first && writable(id))
                {
                    deferred.push_back(id);
                }
            }
            for (auto id : deferred)
            {
                nghttp3_conn_block_stream(state_->native, id);
            }
        }
        state_->bytes_since_turn = 0;
    }
    auto count = nghttp3_conn_writev_stream(state_->native, &result.id, &fin, vectors.data(), vectors.size());
    for (auto id : deferred)
    {
        check(nghttp3_conn_unblock_stream(state_->native, id));
    }
    if (count == 0 && result.id < 0 && !deferred.empty())
    {
        count = nghttp3_conn_writev_stream(state_->native, &result.id, &fin, vectors.data(), vectors.size());
    }
    state_->checked(count);
    result.fin = fin != 0;
    std::size_t remaining = (result.id >= 0 && (result.id & 2) == 0) ? write_slice : SIZE_MAX;
    for (nghttp3_ssize i = 0; i < count; ++i)
    {
        const auto size = std::min(remaining, vectors[i].len);
        if (size)
        {
            result.chunks[result.count++] = {reinterpret_cast<const char*>(vectors[i].base), size};
        }
        remaining -= size;
        if (size < vectors[i].len)
        {
            result.fin = false;
            break;
        }
    }
    return result;
}

void engine::advance(stream_id id, std::size_t count)
{
    state_->checked(nghttp3_conn_add_write_offset(state_->native, id, count));
    if (count)
    {
        if (const auto found = state_->last_service.find(id); found != state_->last_service.end())
        {
            found->second = ++state_->service_clock;
            state_->bytes_since_turn += count;
        }
    }
    if (id == state_->local[0])
    {
        state_->priority_bytes -= std::min(state_->priority_bytes, count);
    }
}

void engine::acknowledge(stream_id id, std::uint64_t count)
{
    state_->checked(nghttp3_conn_update_ack_offset(state_->native, id, count));
}

void engine::resume(stream_id id)
{
    state_->checked(nghttp3_conn_resume_stream(state_->native, id));
}

void engine::block(stream_id id, bool blocked)
{
    if (blocked)
    {
        nghttp3_conn_block_stream(state_->native, id);
    }
    else
    {
        state_->checked(nghttp3_conn_unblock_stream(state_->native, id));
    }
}

bool engine::control_pending() const
{
    return false;
}
} // namespace pace::http3::wire
