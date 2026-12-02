#include <pace/http2/protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/dispatch.hpp"
#include "http/serve_group.hpp"
#include "http/url.hpp"
#include "http2/pool.hpp"
#include "net/proxy_protocol.hpp"
#include "tls/protocol_driver.hpp"
#ifdef PACE_HAS_HTTP2
#include "http2/backend.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>
#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace pace::http2
{
namespace
{
class tcp_driver
{
public:
    explicit tcp_driver(tcp::stream& stream)
        : stream_(stream)
    {
    }

    native_socket_type native_handle() const noexcept
    {
        return stream_.native_handle();
    }

    bool write_wait() const noexcept
    {
        return blocked_write_;
    }

    bool either_wait() const noexcept
    {
        return blocked_write_;
    }

    bool read_allowed() const noexcept
    {
        return true;
    }

    bool write_allowed() const noexcept
    {
        return true;
    }

    bool progress() const noexcept
    {
        return false;
    }

    bool drained() const noexcept
    {
        return true;
    }

    std::optional<std::size_t> read(std::span<char> bytes)
    {
        check();
        for (;;)
        {
            const auto count = ::recv(
                native_handle(),
                bytes.data(),
                static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX)),
                0
            );
            if (count >= 0)
            {
                return static_cast<std::size_t>(count);
            }
            if (would_block())
            {
                return std::nullopt;
            }
            if (!interrupted())
            {
                fail();
            }
        }
    }

    std::size_t write(std::string_view bytes)
    {
        check();
        for (;;)
        {
            int flags = 0;
#if defined(MSG_NOSIGNAL)
            flags = MSG_NOSIGNAL;
#endif
            const auto count = ::send(
                native_handle(),
                bytes.data(),
                static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX)),
                flags
            );
            if (count >= 0)
            {
                blocked_write_ = false;
                return static_cast<std::size_t>(count);
            }
            if (would_block())
            {
                blocked_write_ = true;
                return 0;
            }
            if (!interrupted())
            {
                fail();
            }
        }
    }

private:
    tcp::stream& stream_;
    bool blocked_write_ = false;

    void check()
    {
        if (stream_.context().stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (!stream_.is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::bad_file_descriptor));
        }
        if (io_context::current() != &stream_.context())
        {
            throw std::logic_error("HTTP/2 must run on its owning context");
        }
    }
#ifdef _WIN32
    static bool would_block()
    {
        return WSAGetLastError() == WSAEWOULDBLOCK;
    }

    static bool interrupted()
    {
        return WSAGetLastError() == WSAEINTR;
    }

    [[noreturn]] static void fail()
    {
        throw std::system_error(WSAGetLastError(), std::system_category(), "HTTP/2 TCP I/O");
    }
#else
    static bool would_block()
    {
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }

    static bool interrupted()
    {
        return errno == EINTR;
    }

    [[noreturn]] static void fail()
    {
        throw std::system_error(errno, std::generic_category(), "HTTP/2 TCP I/O");
    }
#endif
};

tcp_driver driver_for(tcp::stream& stream)
{
    return tcp_driver(stream);
}
#ifdef PACE_HAS_TLS
pace::tls::tls_driver driver_for(tls::stream& stream)
{
    return pace::tls::tls_driver(stream);
}
#endif

class tunnel_driver
{
public:
    explicit tunnel_driver(http::tunnel& stream)
        : stream_(stream)
        , ready_(stream.context(), 1)
    {
    }

    task_group* group = nullptr;

    void notify()
    {
        ready_.try_send(true);
    }

    task<void> wait()
    {
        (void)co_await ready_.receive();
    }

    bool read_allowed() const noexcept
    {
        return true;
    }

    bool write_allowed() const noexcept
    {
        return !writing_;
    }

    bool write_wait() const noexcept
    {
        return writing_;
    }

    bool drained() const noexcept
    {
        return !writing_;
    }

    bool progress()
    {
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
        return false;
    }

    std::optional<std::size_t> read(std::span<char> bytes)
    {
        if (count_)
        {
            const auto size = *count_;
            count_.reset();
            std::copy_n(input_.data(), size, bytes.data());
            return size;
        }
        if (!reading_)
        {
            reading_ = true;
            (void)group->spawn(read_input());
        }
        return {};
    }

    std::size_t write(std::string_view bytes)
    {
        // One bounded copy owns bytes while the HTTP/2 pump prepares its next write.
        const auto size = std::min(bytes.size(), input_.size());
        writing_ = true;
        (void)group->spawn(write_output(std::string(bytes.substr(0, size))));
        return size;
    }

private:
    http::tunnel& stream_;
    channel<bool> ready_;
    std::array<char, std::size_t{16} * 1024> input_{};
    std::optional<std::size_t> count_;
    std::exception_ptr failure_;
    bool reading_ = false;
    bool writing_ = false;

    task<void> read_input()
    {
        try
        {
            count_ = co_await stream_.read_some(as_writable_bytes(input_));
        }
        catch (...)
        {
            failure_ = std::current_exception();
        }
        reading_ = false;
        notify();
    }

    task<void> write_output(std::string bytes)
    {
        try
        {
            co_await stream_.write_all(as_bytes(bytes));
        }
        catch (...)
        {
            failure_ = std::current_exception();
        }
        writing_ = false;
        notify();
    }
};

template <class Driver>
void wake_driver(io_context& io, Driver& driver)
{
    if constexpr (requires { driver.notify(); })
    {
        driver.notify();
    }
    else
    {
        io.cancel(driver.native_handle());
    }
}

void check(int result)
{
    if (result < 0)
    {
        throw std::runtime_error(std::string("HTTP/2: ") + wire::strerror(result));
    }
}

bool valid_value(std::string_view value)
{
    return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c == '\t' || (c >= 32 && c != 127); });
}

bool valid_name(std::string_view value)
{
    return !value.empty()
           && std::all_of(
               value.begin(),
               value.end(),
               [](unsigned char c)
               {
                   return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                          || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
               }
           );
}

bool forbidden(std::string_view name)
{
    return name == "connection" || name == "proxy-connection" || name == "keep-alive" || name == "transfer-encoding"
           || name == "upgrade";
}

using fields = http::header_map;

enum class field_kind
{
    request,
    response,
    trailer
};

void add_headers(fields& target, const fields& source, const limits& bounds, field_kind kind)
{
    const bool trailers = kind == field_kind::trailer;
    std::size_t total = 0;
    for (const auto& item : target)
    {
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::length_error("HTTP/2 outbound header limit");
        }
        total += 32; // RFC 9113 SETTINGS_MAX_HEADER_LIST_SIZE accounting.
        if (!valid_value(item.value) || item.name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - item.name.size())
        {
            throw std::length_error("HTTP/2 outbound header limit");
        }
        total += item.name.size() + item.value.size();
    }
    if (target.size() > bounds.max_header_fields)
    {
        throw std::length_error("HTTP/2 outbound header limit");
    }
    for (const auto& item : source)
    {
        auto name = ascii::to_lower(item.name);
        if (!valid_name(name) || !valid_value(item.value) || forbidden(name)
            || (name == "te" && (kind != field_kind::request || !ascii::iequals(item.value, "trailers")))
            || (trailers && (name == "content-length" || name == "host" || name == "te")))
        {
            throw std::invalid_argument("invalid HTTP/2 header");
        }
        if (!trailers && (name == "content-length" || name == "host" || name == "content-type"))
        {
            continue;
        }
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::length_error("HTTP/2 outbound header limit");
        }
        total += 32;
        if (name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - name.size()
            || target.size() >= bounds.max_header_fields)
        {
            throw std::length_error("HTTP/2 outbound header limit");
        }
        total += name.size() + item.value.size();
        target.push_back({std::move(name), item.value, item.never_index});
    }
}

void check_combined_headers(const fields& headers, const fields& trailers, const limits& bounds)
{
    std::size_t count = 0;
    std::size_t bytes = 0;
    for (const auto* group : {&headers, &trailers})
    {
        for (const auto& field : *group)
        {
            if (bounds.max_header_bytes - bytes < 32)
            {
                throw std::length_error("HTTP/2 combined header/trailer limit");
            }
            bytes += 32;
            if (++count > bounds.max_header_fields || field.name.size() > bounds.max_header_bytes - bytes
                || field.value.size() > bounds.max_header_bytes - bytes - field.name.size())
            {
                throw std::length_error("HTTP/2 combined header/trailer limit");
            }
            bytes += field.name.size() + field.value.size();
        }
    }
}

struct stream_state
{
    std::shared_ptr<http::stream_exchange> flow;
    std::shared_ptr<http::pool_request> job;
    http::request request;
    http::response response;
    std::string outgoing;
    fields trailers;
    std::size_t offset = 0, header_bytes = 0, header_fields = 0, decoded_bytes = 0, result_index = 0;
    std::size_t buffered = 0, trailer_bytes = 0, trailer_fields = 0, informational = 0;
    std::size_t response_header_bytes = 0, response_header_fields = 0;
    std::uint16_t authority_default_port = 0;
    std::string_view::size_type authority_index = std::string_view::npos;
    bool wire_closed = false;
#ifdef PACE_HTTP2_NGHTTP2
    bool head_sent = false, end_queued = false, provider = false;
#endif
    bool incoming_complete = false, trailer_block = false, final_status = false, replied = false, resetting = false;
};

struct request_fields
{
    fields headers, trailers;
};

struct session
{
    wire::session* native = nullptr;
    limits bounds;
    bool server;
    http::http_dispatch* dispatch = nullptr;
    std::map<int32_t, stream_state> streams;
    std::deque<int32_t> ready;
    std::vector<http::response> responses;
    std::exception_ptr failure, refused;
    std::size_t accepted = 0, completed = 0, buffered = 0;
    bool goaway = false, peer_settings = false, settings_acknowledged = false;
    std::uint32_t peer_error = wire::no_error, local_error = wire::no_error;
#ifdef PACE_HTTP2_NGHTTP2
    std::chrono::steady_clock::time_point rate_window{};
    std::array<std::size_t, 4> received_frames{};
    std::size_t field_block_bytes = 0, field_block_frames = 0;
    std::set<std::int32_t> idle_priorities;
    std::int32_t last_peer_stream = 0, last_accepted_stream = 0;
    bool quota_draining = false, quota_goaway_submitted = false, output_overflow = false;
#endif

    explicit session(bool is_server, limits value)
        : bounds(value)
        , server(is_server)
    {
        if (!bounds.max_header_bytes || !bounds.max_header_fields || !bounds.max_concurrent_streams
            || bounds.max_concurrent_streams > 10000 || !bounds.max_requests_per_connection
            || !bounds.max_concurrent_handlers || bounds.max_concurrent_handlers > 10000
            || !bounds.max_header_block_bytes || !bounds.max_header_block_frames || !bounds.max_decoded_header_bytes
            || bounds.max_dynamic_table_bytes > UINT32_MAX || bounds.abuse_window.count() <= 0
            || bounds.settings_ack_timeout.count() <= 0 || bounds.initial_stream_receive_window > INT32_MAX
            || bounds.connection_receive_window < 65535 || bounds.connection_receive_window > INT32_MAX
            || !bounds.max_queued_control_frames || bounds.max_queued_output_bytes < 128)
        {
            throw std::invalid_argument("invalid HTTP/2 limits");
        }
        bounds.max_buffered_body_bytes = std::max(bounds.max_buffered_body_bytes, bounds.max_body_bytes);
        native = wire::create(
            server,
            bounds,
            this,
            begin_headers,
            header,
            data,
            frame,
            closed
#ifdef PACE_HTTP2_NGHTTP2
            ,
            begin_frame,
            before_send
#endif
        );
        try
        {
            wire::setting settings[] = {
                {wire::settings_max_concurrent_streams, static_cast<uint32_t>(bounds.max_concurrent_streams)},
                {wire::settings_max_header_list_size,
                 static_cast<uint32_t>(std::min<std::size_t>(bounds.max_header_bytes, UINT32_MAX))},
                {server ? wire::settings_enable_connect_protocol : wire::settings_enable_push, server ? 1U : 0U},
                {wire::settings_header_table_size, static_cast<std::uint32_t>(bounds.max_dynamic_table_bytes)},
                {wire::settings_no_rfc7540_priorities, 1},
                {wire::settings_initial_window_size, bounds.initial_stream_receive_window}
            };
            check(wire::submit_settings(native, wire::flag_none, settings, std::size(settings)));
            check(wire::set_connection_receive_window(native, bounds.connection_receive_window));
        }
        catch (...)
        {
            wire::del(native);
            throw;
        }
    }

    ~session()
    {
        wire::del(native);
    }

    session(const session&) = delete;
    session& operator=(const session&) = delete;

    template <class F>
    static int callback(void* pointer, F&& action) noexcept
    {
        auto& self = *static_cast<session*>(pointer);
        try
        {
            action(self);
            return 0;
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return wire::err_callback_failure;
        }
    }

    std::uint32_t protocol_failure() const
    {
        const auto engine_error = wire::connection_error(native);
        return engine_error != wire::no_error ? engine_error : local_error != wire::no_error ? local_error : peer_error;
    }

    void abort(std::uint32_t code)
    {
        local_error = code;
        check(wire::terminate_session(native, code));
    }

    void rethrow()
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

#ifdef PACE_HTTP2_NGHTTP2
    void track_peer_stream(std::int32_t id)
    {
        last_peer_stream = id;
        idle_priorities.erase(idle_priorities.begin(), idle_priorities.upper_bound(id));
    }

    bool finish_quota_drain()
    {
        if (!quota_draining || quota_goaway_submitted || !streams.empty() || protocol_failure() != wire::no_error)
        {
            return false;
        }
        check(nghttp2_submit_goaway(native, wire::flag_none, last_accepted_stream, wire::no_error, nullptr, 0));
        quota_goaway_submitted = true;
        return true;
    }

    bool allow_frame(std::size_t index, std::size_t limit)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - rate_window >= bounds.abuse_window)
        {
            received_frames.fill(0);
            rate_window = now;
        }
        return received_frames[index]++ < limit;
    }

    static int begin_frame(wire::session*, const wire::frame_header* head, void* pointer)
    {
        auto& self = *static_cast<session*>(pointer);
        bool allowed = true;
        switch (head->type)
        {
            case wire::rst_stream:
                allowed = self.allow_frame(0, self.bounds.max_resets_per_window);
                break;
            case wire::settings:
                allowed = self.allow_frame(1, self.bounds.max_settings_per_window);
                break;
            case wire::ping:
                allowed = self.allow_frame(2, self.bounds.max_pings_per_window);
                break;
            case wire::headers:
                self.field_block_bytes = 0;
                self.field_block_frames = 0;
                [[fallthrough]];
            case wire::continuation:
                allowed = ++self.field_block_frames <= self.bounds.max_header_block_frames
                          && head->length <= self.bounds.max_header_block_bytes - self.field_block_bytes;
                if (allowed)
                {
                    self.field_block_bytes += head->length;
                }
                break;
            default:
                if (head->length == 0
                    && ((head->type == wire::data && !(head->flags & wire::flag_end_stream)) || head->type > 9))
                {
                    allowed = self.allow_frame(3, self.bounds.max_empty_frames_per_window);
                }
                break;
        }
        if (allowed)
        {
            return 0;
        }
        (void)callback(pointer, [](session& state) { state.abort(wire::enhance_your_calm); });
        return wire::err_callback_failure;
    }

    static int before_send(wire::session*, const wire::frame* frame, void* pointer)
    {
        auto& self = *static_cast<session*>(pointer);
        if (frame->hd.type == wire::headers)
        {
            if (auto found = self.streams.find(frame->hd.stream_id); found != self.streams.end())
            {
                found->second.head_sent = true;
            }
        }
        if (frame->hd.type == wire::rst_stream && frame->rst_stream.error_code != wire::cancel
            && frame->rst_stream.error_code != wire::internal_error
            && frame->rst_stream.error_code != wire::connect_error
            && !self.allow_frame(0, self.bounds.max_resets_per_window))
        {
            (void)callback(pointer, [](session& state) { state.abort(wire::enhance_your_calm); });
            return NGHTTP2_ERR_CANCEL;
        }
        return 0;
    }

#endif

    static int begin_headers(wire::session*, const wire::frame* frame, void* pointer)
    {
#ifdef PACE_HTTP2_NGHTTP2
        const auto& state = *static_cast<session*>(pointer);
        if (state.server && frame->headers.cat == wire::hcat_request
            && state.accepted == state.bounds.max_requests_per_connection)
        {
            const auto result = callback(
                pointer,
                [&](session& self)
                {
                    const auto id = frame->hd.stream_id;
                    self.track_peer_stream(id);
                    check(wire::submit_rst_stream(self.native, wire::flag_none, id, wire::refused_stream));
                    if (!self.quota_draining)
                    {
                        // A final GOAWAY makes nghttp2 ignore new HEADERS. Keep their callbacks active until
                        // accepted streams finish so requests already in flight can receive REFUSED_STREAM.
                        check(nghttp2_submit_shutdown_notice(self.native));
                        self.quota_draining = true;
                    }
                }
            );
            // Keep HPACK synchronized without delivering fields or dispatching the request.
            return result == 0 ? NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE : result;
        }
#endif
        return callback(
            pointer,
            [&](session& self)
            {
                if (self.server && frame->headers.cat == wire::hcat_request)
                {
                    auto& state = self.streams[frame->hd.stream_id];
                    std::size_t open = self.streams.size();
#ifdef PACE_HTTP2_NGHTTP2
                    self.track_peer_stream(frame->hd.stream_id);
                    open += self.idle_priorities.size();
#endif
                    if (self.accepted >= self.bounds.max_requests_per_connection
                        || open > self.bounds.max_concurrent_streams)
                    {
                        self.reset(frame->hd.stream_id, state, wire::refused_stream);
                        return;
                    }
                    ++self.accepted;
#ifdef PACE_HTTP2_NGHTTP2
                    self.last_accepted_stream = frame->hd.stream_id;
#endif
                    state.request.version = "HTTP/2";
                    state.request.method.clear();
                    state.request.target.clear();
                }
                auto found = self.streams.find(frame->hd.stream_id);
                if (found == self.streams.end())
                {
                    throw std::runtime_error("unexpected HTTP/2 stream");
                }
                auto& state = found->second;
                state.decoded_bytes = 0;
                state.trailer_block = frame->headers.cat == wire::hcat_headers && (self.server || state.final_status);
                if (!self.server && !state.trailer_block)
                {
                    state.response.headers.clear();
                    state.response.status = 0;
                    state.response.version = "HTTP/2";
                    state.response.content_type.clear();
                }
            }
        );
    }

    void store_header(int32_t id, stream_state& state, http::header_field field)
    {
        auto& key = field.name;
        auto& text = field.value;
        if (state.trailer_block)
        {
            const auto size = key.size() + text.size() + 32;
            if (key.starts_with(':') || key == "content-length" || key == "host" || key == "te"
                || state.trailer_fields == bounds.max_trailer_fields
                || size > bounds.max_trailer_bytes - state.trailer_bytes)
            {
                reset(id, state, wire::protocol_error);
                return;
            }
            ++state.trailer_fields;
            state.trailer_bytes += size;
            (state.flow ? state.flow->trailers
             : server   ? state.request.trailers
                        : state.response.trailers)
                .push_back(std::move(field));
        }
        else if (key == ":method" && server)
        {
            state.request.method = std::move(text);
        }
        else if (key == ":protocol" && server)
        {
            state.request.connect_protocol = std::move(text);
        }
        else if (key == ":path" && server)
        {
            state.request.target = std::move(text);
        }
        else if (key == ":authority" && server)
        {
            state.authority_index = state.request.headers.size();
            state.request.headers.push_back({"host", std::move(text), field.never_index});
        }
        else if (key == ":scheme" && server)
        {
            state.authority_default_port = text == "https" ? 443 : text == "http" ? 80 : 0;
        }
        else if (key == ":status" && !server)
        {
            unsigned status = 0;
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), status);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || text.size() != 3 || status < 100
                || status > 599)
            {
                throw std::runtime_error("invalid HTTP/2 response status");
            }
            state.response.status = status;
            state.final_status = status >= 200;
            if (!state.final_status && state.informational++ == bounds.max_informational_responses)
            {
                reset(id, state, wire::protocol_error);
            }
        }
        else if (!key.starts_with(':'))
        {
            if (!server && key == "content-type")
            {
                state.response.content_type = text;
            }
            (server ? state.request.headers : state.response.headers).push_back(std::move(field));
        }
    }

#ifdef PACE_HTTP2_NGHTTP2
    static int header(
        wire::session*,
        const wire::frame* frame,
        const std::uint8_t* name,
        std::size_t name_length,
        const std::uint8_t* value,
        std::size_t value_length,
        std::uint8_t flags,
        void* pointer
    )
    {
        return callback(
            pointer,
            [&](session& self)
            {
                const auto id = frame->hd.stream_id;
                auto& state = self.streams.at(id);
                if (state.resetting)
                {
                    return;
                }
                auto available = self.bounds.max_header_bytes - state.header_bytes;
                if (available < 32 || name_length > available - 32 || value_length > available - 32 - name_length
                    || ++state.header_fields > self.bounds.max_header_fields)
                {
                    self.reset(id, state, wire::protocol_error);
                    return;
                }
                state.header_bytes += 32 + name_length + value_length;
                available = self.bounds.max_decoded_header_bytes - state.decoded_bytes;
                if (name_length > available || value_length > available - name_length)
                {
                    self.abort(wire::enhance_your_calm);
                    throw std::length_error("HTTP/2 decoded field section limit");
                }
                state.decoded_bytes += name_length + value_length;
                const std::string_view key(reinterpret_cast<const char*>(name), name_length);
                const std::string_view text(reinterpret_cast<const char*>(value), value_length);
                if (!valid_value(text) || forbidden(key) || (!key.starts_with(':') && !valid_name(key))
                    || (key == "te" && !self.server))
                {
                    self.reset(id, state, wire::protocol_error);
                    return;
                }
                self.store_header(
                    id,
                    state,
                    {std::string(key), std::string(text), (flags & wire::nv_flag_no_index) != 0}
                );
            }
        );
    }
#else
    static int header(wire::session*, const wire::frame* frame, fields& decoded, std::size_t list_size, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                const auto id = frame->hd.stream_id;
                auto& state = self.streams.at(id);
                if (state.resetting)
                {
                    return;
                }
                if (list_size > self.bounds.max_header_bytes - state.header_bytes
                    || decoded.size() > self.bounds.max_header_fields - state.header_fields)
                {
                    self.reset(id, state, wire::protocol_error);
                    return;
                }
                state.header_bytes += list_size;
                state.header_fields += decoded.size();
                for (auto& field : decoded)
                {
                    self.store_header(id, state, std::move(field));
                    if (state.resetting)
                    {
                        break;
                    }
                }
            }
        );
    }
#endif

    static int data(wire::session*, uint8_t, int32_t id, const uint8_t* bytes, size_t size, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(id);
                auto& body = self.server ? state.request.body : state.response.body;
                const bool too_large =
                    state.flow ? !state.flow->accepts(size) : size > self.bounds.max_body_bytes - body.size();
                const bool buffer_full =
                    self.server && !state.flow && size > self.bounds.max_buffered_body_bytes - self.buffered;
                if (state.resetting || too_large || buffer_full
                    || (!self.server && state.request.method != "CONNECT" && state.response.status == 205 && size != 0))
                {
                    check(wire::consume_connection(self.native, size));
                    if (!state.resetting)
                    {
                        self.reset(
                            id,
                            state,
                            buffer_full && !too_large && !state.incoming_complete ? wire::refused_stream
                                                                                  : wire::protocol_error
                        );
                    }
                    return;
                }
                if (state.flow)
                {
                    state.flow->append(bytes, size);
                    return;
                }
                body.append(reinterpret_cast<const char*>(bytes), size);
                if (self.server)
                {
                    self.buffered += size;
                    state.buffered += size;
                }
                check(wire::consume_connection(self.native, size));
                check(wire::consume_stream(self.native, id, size));
            }
        );
    }

    static int frame(wire::session*, const wire::frame* frame, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                if (frame->hd.type == wire::settings)
                {
                    if ((frame->hd.flags & wire::flag_ack) != 0)
                    {
                        self.settings_acknowledged = true;
                    }
                    else
                    {
                        self.peer_settings = true;
                    }
                }
#ifdef PACE_HTTP2_NGHTTP2
                if (frame->hd.type == wire::data && frame->data.padlen != 0 && frame->data.padlen == frame->hd.length
                    && !(frame->hd.flags & wire::flag_end_stream)
                    && !self.allow_frame(3, self.bounds.max_empty_frames_per_window))
                {
                    self.abort(wire::enhance_your_calm);
                    return;
                }
#endif
                if (frame->hd.type == wire::goaway)
                {
                    self.goaway = true;
                    self.peer_error = frame->goaway.error_code;
#ifdef PACE_HTTP2_NGHTTP2
                    if (!self.server)
                    {
                        self.refuse_unopened();
                    }
#endif
                }
#ifdef PACE_HTTP2_NGHTTP2
                if (frame->hd.type == NGHTTP2_PRIORITY_UPDATE)
                {
                    const auto id = static_cast<const nghttp2_ext_priority_update*>(frame->ext.payload)->stream_id;
                    if (id > self.last_peer_stream && id % 2 != 0 && !self.idle_priorities.contains(id))
                    {
                        if (self.idle_priorities.size() + self.streams.size() >= self.bounds.max_concurrent_streams)
                        {
                            self.abort(wire::protocol_error);
                        }
                        else
                        {
                            self.idle_priorities.insert(id);
                        }
                    }
                    return;
                }
#endif
                if (frame->hd.type == wire::rst_stream)
                {
                    const auto found = self.streams.find(frame->hd.stream_id);
                    if (found != self.streams.end() && found->second.flow && !found->second.resetting
                        && found->second.flow->tunneled)
                    {
                        found->second.flow->failure = std::make_exception_ptr(
                            std::system_error(std::make_error_code(std::errc::connection_reset), "HTTP/2 tunnel reset")
                        );
                    }
                    return;
                }
                if (frame->hd.type != wire::headers && frame->hd.type != wire::data)
                {
                    return;
                }
                auto& state = self.streams.at(frame->hd.stream_id);
                if (state.resetting)
                {
                    return;
                }
                if (self.server && frame->hd.type == wire::headers && frame->headers.cat == wire::hcat_request)
                {
                    state.request.connection = self.dispatch->connection;
                    if (state.authority_default_port
                        && state.authority_default_port
                               != (self.dispatch->connection && self.dispatch->connection->secure ? 443 : 80))
                    {
                        auto info = std::make_shared<http::connection_info>(
                            self.dispatch->connection ? *self.dispatch->connection : http::connection_info{}
                        );
                        info->authority_default_port = state.authority_default_port;
                        state.request.connection = std::move(info);
                    }
                    if (state.request.method == "CONNECT" && state.request.connect_protocol.empty())
                    {
                        if (state.authority_index == std::string_view::npos
                            || !http::http_url::valid_connect_authority(
                                state.request.headers[state.authority_index].value
                            ))
                        {
                            self.reset(frame->hd.stream_id, state, wire::protocol_error);
                            return;
                        }
                        state.request.target = state.request.headers[state.authority_index].value;
                    }
                    http::join_cookie_fields(state.request.headers);
                    state.flow = self.dispatch->select(state.request, self.bounds.max_streamed_body_bytes);
                    if (state.flow || state.request.method == "CONNECT")
                    {
                        self.ready.push_back(frame->hd.stream_id);
                    }
                }
                if (!self.server && frame->hd.type == wire::headers)
                {
                    if (state.flow && state.final_status && !state.trailer_block)
                    {
                        if (state.request.method == "CONNECT" && state.response.status < 300)
                        {
                            state.flow->accept_tunnel();
                        }
                        state.flow->response_head->try_send(state.response);
                    }
                }
                if ((frame->hd.flags & wire::flag_end_stream) != 0)
                {
                    state.incoming_complete = true;
                    if (state.flow)
                    {
                        state.flow->end_input();
                    }
                    else if (self.server && state.request.method != "CONNECT")
                    {
                        self.ready.push_back(frame->hd.stream_id);
                    }
                }
            }
        );
    }

    static int closed(wire::session*, int32_t id, uint32_t error, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto found = self.streams.find(id);
                if (found == self.streams.end())
                {
                    return;
                }
                auto& state = found->second;
                const auto tunnel_failure = state.flow ? state.flow->failure : std::exception_ptr{};
                if (!self.server)
                {
                    if (tunnel_failure || error != wire::no_error || !state.incoming_complete || !state.final_status)
                    {
                        const bool refused = error == wire::refused_stream && !state.final_status;
                        auto failure = refused
                                           ? std::make_exception_ptr(http::request_refused("HTTP/2 request refused"))
                                           : std::make_exception_ptr(
                                                 http::protocol_error("HTTP/2 stream reset or incomplete response")
                                             );
                        if (state.job)
                        {
                            if (!state.job->done)
                            {
                                if (refused && !self.goaway && !state.flow)
                                {
                                    state.job->outgoing.body = std::move(state.outgoing);
                                    state.job->refuse(failure);
                                }
                                else
                                {
                                    state.job->fail(tunnel_failure ? tunnel_failure : failure);
                                }
                            }
                        }
                        else if (error == wire::refused_stream && self.goaway)
                        {
                            self.refused = std::move(failure);
                        }
                        else
                        {
                            std::rethrow_exception(failure);
                        }
                    }
                    else if (state.job)
                    {
                        state.job->complete(std::move(state.response));
                    }
                    else
                    {
                        self.responses.at(state.result_index) = std::move(state.response);
                    }
                    ++self.completed;
                }
                if (self.dispatch && error != wire::no_error)
                {
                    self.dispatch->cancel(id);
                }
                self.buffered -= std::exchange(state.buffered, 0);
                if (state.flow)
                {
                    if (!self.server || tunnel_failure || error != wire::no_error)
                    {
                        state.flow->close();
                    }
                    if (error == wire::no_error && !tunnel_failure && !state.resetting
                        && (self.server ? !state.flow->finished : !state.flow->input.empty()))
                    {
                        // Wire completion and delivery to the coroutine are distinct events.
                        state.wire_closed = true;
                        return;
                    }
                    self.discard_input(state);
                }
                std::erase(self.ready, id);
                self.streams.erase(found);
            }
        );
    }

    void discard_input(stream_state& stream)
    {
        auto& flow = *stream.flow;
        check(wire::consume_connection(native, std::exchange(flow.credit, 0) + flow.input.size()));
        flow.input.clear();
    }

    void return_credit(int32_t id, stream_state& stream)
    {
        if (const auto credit = std::exchange(stream.flow->credit, 0))
        {
            check(wire::consume_connection(native, credit));
            if (!stream.wire_closed)
            {
                check(wire::consume_stream(native, id, credit));
            }
        }
    }

    void stop_datagram_tunnels()
    {
        for (auto& [id, stream] : streams)
        {
            if (stream.flow && stream.flow->datagram_protocol && !stream.resetting && !stream.wire_closed)
            {
                reset(id, stream, wire::cancel);
            }
        }
    }

    void reset(int32_t id, stream_state& stream, uint32_t code)
    {
        check(wire::submit_rst_stream(native, wire::flag_none, id, code));
        stream.resetting = true;
        if (dispatch)
        {
            dispatch->cancel(id);
        }
        buffered -= std::exchange(stream.buffered, 0);
        std::string{}.swap(server ? stream.request.body : stream.response.body);
        if (stream.flow)
        {
            stream.flow->close();
            discard_input(stream);
        }
    }

#ifdef PACE_HTTP2_NGHTTP2
    void refuse_unopened()
    {
        for (auto& [id, stream] : streams)
        {
            if (stream.head_sent || stream.resetting)
            {
                continue;
            }
            reset(id, stream, wire::refused_stream);
            if (stream.job)
            {
                stream.job->fail(
                    std::make_exception_ptr(http::protocol_error("HTTP/2 request refused before HEADERS"))
                );
            }
        }
    }
#endif

    void finish_data(int32_t id, stream_state& stream)
    {
#ifdef PACE_HTTP2_NGHTTP2
        if (!stream.provider || !stream.head_sent || stream.end_queued || stream.resetting || stream.wire_closed)
        {
            return;
        }
        if (wire::get_remote_window_size(native) <= 0 || wire::get_stream_remote_window_size(native, id) <= 0)
        {
            // nghttp2 does not call a DATA provider at zero credit. A trailing
            // field section (empty if needed) can close the stream independently.
            stream.end_queued = true;
            check(wire::submit_trailer(native, id, std::move(stream.trailers)));
        }
#else
        (void)stream;
        wire::mark_data_finished(native, id);
#endif
    }

    bool blocked_output() const
    {
#ifdef PACE_HTTP2_NGHTTP2
        return output_overflow;
#else
        return wire::output_blocked(native);
#endif
    }

    static std::ptrdiff_t provide(
        wire::session* native,
        int32_t id,
        uint8_t* buffer,
        size_t length,
        uint32_t* flags,
        wire::data_source* source,
        void* pointer
    ) noexcept
    {
        auto& self = *static_cast<session*>(pointer);
        try
        {
            auto& state = *static_cast<stream_state*>(source->ptr);
#ifdef PACE_HTTP2_NGHTTP2
            if (state.end_queued)
            {
                *flags |= wire::data_flag_eof | wire::data_flag_no_end_stream;
                return 0;
            }
#endif
            if (state.flow && state.flow->started)
            {
                auto& flow = *state.flow;
                if (flow.output.empty())
                {
                    if (!flow.write_finished)
                    {
                        flow.deferred = true;
                        return wire::err_deferred;
                    }
                    *flags |= wire::data_flag_eof;
#ifdef PACE_HTTP2_NGHTTP2
                    state.end_queued = true;
#endif
                    if (!state.trailers.empty())
                    {
                        *flags |= wire::data_flag_no_end_stream;
                        check(wire::submit_trailer(native, id, std::move(state.trailers)));
                    }
                    return 0;
                }
                const auto count = std::min(length, flow.output.size() - flow.offset);
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): binary DATA payload
                std::memcpy(buffer, flow.output.data() + flow.offset, count);
                flow.offset += count;
                if (flow.offset == flow.output.size())
                {
                    flow.release_output();
                }
                return static_cast<std::ptrdiff_t>(count);
            }
            const auto count = std::min(length, state.outgoing.size() - state.offset);
            if (count)
            {
                // NOLINTNEXTLINE(bugprone-not-null-terminated-result): binary DATA payload, not a C string
                std::memcpy(buffer, state.outgoing.data() + state.offset, count);
            }
            state.offset += count;
            if (state.offset == state.outgoing.size())
            {
                *flags |= wire::data_flag_eof;
#ifdef PACE_HTTP2_NGHTTP2
                state.end_queued = true;
#endif
                if (!state.trailers.empty())
                {
                    *flags |= wire::data_flag_no_end_stream;
                    check(wire::submit_trailer(native, id, std::move(state.trailers)));
                }
            }
            return static_cast<std::ptrdiff_t>(count);
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return wire::err_callback_failure;
        }
    }

    void submit_batch(const std::string& authority, std::vector<http::request>& pending, const std::string& scheme)
    {
        if (authority.empty() || !valid_value(authority) || authority.find_first_of(" /\t") != std::string::npos)
        {
            throw std::invalid_argument("HTTP/2 requires an authority");
        }
        auto requests = std::move(pending);
        if (requests.empty() || requests.size() > bounds.max_concurrent_streams
            || requests.size() > bounds.max_requests_per_connection)
        {
            throw std::invalid_argument("HTTP/2 batch exceeds configured stream limit");
        }
        responses.resize(requests.size());
        for (std::size_t index = 0; index < requests.size(); ++index)
        {
            auto& request = requests[index];
            auto fields = prepare_request(authority, request, scheme, nullptr);
            open_request(request, std::move(fields), index, {});
        }
    }

    request_fields prepare_request(
        const std::string& authority,
        const http::request& request,
        const std::string& scheme,
        const http::stream_exchange* flow
    ) const
    {
        const bool connect = request.method == "CONNECT";
        const bool extended = connect && !request.connect_protocol.empty();
        const bool classic = connect && !extended;
        if (request.method.empty() || !valid_name(ascii::to_lower(request.method))
            || (connect
                && (!flow || flow->declared || (extended && !valid_name(ascii::to_lower(request.connect_protocol)))))
            || (!connect && !request.connect_protocol.empty())
            || (classic && !http::http_url::valid_connect_authority(authority))
            || (!classic
                && (request.target.empty() || (request.target.front() != '/' && request.target != "*")
                    || (request.target == "*" && request.method != "OPTIONS")))
            || !valid_value(request.target) || request.target.find_first_of(" \t") != std::string::npos
            || request.body.size() > bounds.max_body_bytes)
        {
            throw std::invalid_argument("invalid HTTP/2 request");
        }
        fields headers;
        headers.reserve(5 + request.headers.size());
        headers.push_back({":method", request.method});
        headers.push_back({":authority", authority});
        if (!classic)
        {
            headers.push_back({":scheme", scheme});
            headers.push_back({":path", request.target});
        }
        if (extended)
        {
            headers.push_back({":protocol", request.connect_protocol});
        }
        else if (!flow)
        {
            headers.push_back({"content-length", std::to_string(request.body.size())});
        }
        else if (auto length = flow->declared)
        {
            headers.push_back({"content-length", std::to_string(*length)});
        }
        // Preserve the request content type; it is not generated by request.
        for (const auto& h : request.headers)
        {
            if (ascii::to_lower(h.name) == "content-type")
            {
                headers.push_back({"content-type", h.value, h.never_index});
            }
        }
        add_headers(headers, request.headers, bounds, field_kind::request);
        fields trailers;
        add_headers(trailers, request.trailers, bounds, field_kind::trailer);
        check_combined_headers(headers, trailers, bounds);
        return {std::move(headers), std::move(trailers)};
    }

    void open_request(
        http::request& request,
        request_fields fields,
        std::size_t index,
        const std::shared_ptr<http::pool_request>& job
    )
    {
        const bool streaming = job && job->flow;
        // Reserve the predicted client stream id so the provider's state has
        // a stable address before the first mem_send call.
        const auto predicted = static_cast<int32_t>(wire::get_next_stream_id(native));
        auto& state = streams[predicted];
        state.job = job;
        if (streaming)
        {
            state.flow = job->flow;
        }
        state.result_index = index;
        state.request.method = request.method;
        state.request.connect_protocol = request.connect_protocol;
        state.outgoing = std::move(request.body);
        state.trailers = std::move(fields.trailers);
        wire::data_provider provider{};
        provider.source.ptr = &state;
        provider.read_callback = provide;
        const bool has_provider = streaming || !state.outgoing.empty() || !state.trailers.empty();
#ifdef PACE_HTTP2_NGHTTP2
        state.provider = has_provider;
#endif
        const auto id = wire::submit_request(native, std::move(fields.headers), has_provider ? &provider : nullptr);
        check(id);
        if (streaming ? state.flow->write_finished && state.flow->output.empty() : state.outgoing.empty())
        {
            finish_data(id, state);
        }
        if (id != predicted)
        {
            throw std::runtime_error("HTTP/2 stream allocation mismatch");
        }
    }

    void respond(int32_t id, http::response result, bool streaming = false)
    {
        auto& state = streams.at(id);
        if (result.status < 200 || result.status > 599 || result.body.size() > bounds.max_body_bytes
            || !valid_value(result.content_type))
        {
            throw std::invalid_argument("invalid HTTP/2 response");
        }
        const bool tunnel = state.request.method == "CONNECT" && result.status < 300;
        const bool no_body =
            !tunnel
            && (state.request.method == "HEAD" || result.status == 204 || result.status == 205 || result.status == 304);
        fields headers;
        headers.reserve(3 + result.headers.size());
        headers.push_back({":status", std::to_string(result.status)});
        const auto length = streaming ? state.flow->declared : std::optional(result.body.size());
        if (result.status != 204 && result.status != 304 && (length || result.status == 205)
            && (state.request.method != "CONNECT" || result.status >= 300))
        {
            headers.push_back({"content-length", std::to_string(result.status == 205 ? 0 : length.value_or(0))});
        }
        if (!result.content_type.empty())
        {
            const auto* original = result.headers.find(http::header_names::content_type);
            headers.push_back(
                {"content-type", result.content_type, original != result.headers.end() && original->never_index}
            );
        }
        add_headers(headers, result.headers, bounds, field_kind::response);
        if (!no_body)
        {
            state.outgoing = std::move(result.body);
            add_headers(state.trailers, result.trailers, bounds, field_kind::trailer);
        }
        check_combined_headers(headers, state.trailers, bounds);
        if (streaming)
        {
            for (const auto& field : headers)
            {
                state.response_header_bytes += field.name.size() + field.value.size() + 32;
            }
            state.response_header_fields = headers.size();
        }
        wire::data_provider provider{};
        provider.source.ptr = &state;
        provider.read_callback = provide;
        const bool has_provider = !no_body && (streaming || !state.outgoing.empty() || !state.trailers.empty());
#ifdef PACE_HTTP2_NGHTTP2
        state.provider = has_provider;
#endif
        check(wire::submit_response(native, id, headers, has_provider ? &provider : nullptr));
        if (!streaming && state.outgoing.empty())
        {
            finish_data(id, state);
        }
        state.replied = true;
    }

    // Copy engine-owned frame data before the next mem_send call. Batching
    // reduces syscall/TLS-record overhead. The 64 KiB batching threshold may
    // be exceeded by the final frame; protocol/message limits bound that frame.
    void output(std::string& bytes)
    {
#ifndef PACE_HTTP2_NGHTTP2
        wire::take_output(native, bytes);
#else
        bytes.clear();
        while (bytes.size() < std::size_t{64} * 1024)
        {
            const uint8_t* data = nullptr;
            const auto size = wire::mem_send(native, &data);
            if (protocol_failure() == wire::no_error)
            {
                rethrow();
            }
            if (size < 0)
            {
                check(static_cast<int>(size));
            }
            if (!size)
            {
                bool submitted = false;
                // SETTINGS or another writer can use up the credit after the application
                // publishes EOF. Recheck after nghttp2 has no more writable DATA.
                if (protocol_failure() == wire::no_error)
                {
                    for (auto& [id, stream] : streams)
                    {
                        if (!stream.end_queued && stream.provider
                            && (stream.flow ? stream.flow->write_finished && stream.flow->output.empty()
                                            : stream.outgoing.empty()))
                        {
                            finish_data(id, stream);
                            submitted |= stream.end_queued;
                        }
                    }
                }
                if (!submitted)
                {
                    break;
                }
                continue;
            }
            bytes.append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(size));
        }
#endif
    }

    void receive(std::span<const char> input)
    {
        const auto count = wire::mem_recv(native, reinterpret_cast<const uint8_t*>(input.data()), input.size());
        if (protocol_failure() != wire::no_error)
        {
            return;
        }
#ifdef PACE_HTTP2_NGHTTP2
        const auto queued = nghttp2_session_get_outbound_queue_size(native);
        if (queued > bounds.max_queued_control_frames
            && queued - bounds.max_queued_control_frames > bounds.max_concurrent_streams)
        {
            output_overflow = true;
            abort(wire::enhance_your_calm);
            return;
        }
#endif
        rethrow();
        if (count < 0)
        {
            check(static_cast<int>(count));
        }
        if (static_cast<std::size_t>(count) != input.size())
        {
            throw std::runtime_error("incomplete HTTP/2 input consumption");
        }
    }
};

// The driver alone touches the engine and the transport. Its stable input and
// pending-output buffers also satisfy OpenSSL's WANT_* retry requirements.
template <class Driver>
struct pump
{
    session& state;
    Driver& driver;
    std::array<char, 64 * 1024> input{};
    std::string output;
    std::size_t offset = 0;
    bool eof = false;
    bool timeout = false;
    io_context::timer_handle settings_timer;

    pump(session& value, Driver& transport, io_context& io)
        : state(value)
        , driver(transport)
        , settings_timer(io.call_after(
              value.bounds.settings_ack_timeout,
              [this, &io]
              {
                  if (!state.settings_acknowledged && state.protocol_failure() == wire::no_error)
                  {
                      state.abort(wire::settings_timeout);
                      timeout = true;
                      wake_driver(io, driver);
                  }
              }
          ))
    {
    }

    ~pump()
    {
        settings_timer.cancel();
    }

    bool step(bool receive = true)
    {
        bool progress = driver.progress();
        // A TLS read that needs a write must be retried before new SSL writes.
        if (!eof && receive && driver.read_allowed() && wire::want_read(state.native))
        {
            for (unsigned attempt = 0; attempt < 4; ++attempt)
            {
                const auto count = driver.read(input);
                if (!count)
                {
                    break;
                }
                if (!*count)
                {
                    eof = true;
                    break;
                }
                state.receive(std::span<const char>(input.data(), *count));
                progress = true;
                if (state.protocol_failure() != wire::no_error || !wire::want_read(state.native))
                {
                    break;
                }
            }
        }
        if (offset == output.size())
        {
            state.output(output);
            offset = 0;
        }
        if (offset < output.size() && driver.write_allowed())
        {
            const auto count = driver.write(std::string_view(output).substr(offset));
            offset += count;
            progress = progress || count != 0;
        }
        progress = driver.progress() || progress;
        if (state.blocked_output() && (offset != output.size() || !driver.drained()))
        {
            throw http::protocol_error("HTTP/2 output queue limit");
        }
        return progress;
    }

    bool drained() const
    {
        return offset == output.size() && !wire::want_write(state.native) && driver.drained();
    }
};

template <class Driver>
task<void> wait_driver(
    io_context& io,
    Driver& driver,
    const bool* wake = nullptr,
    bool output_only = false,
    const bool* timeout = nullptr
)
{
    try
    {
        if constexpr (requires { driver.wait(); })
        {
            co_await driver.wait();
        }
        else if (!output_only && driver.either_wait())
        {
            co_await io.wait_ready(driver.native_handle());
        }
        else if (output_only || driver.write_wait())
        {
            co_await io.wait_writable(driver.native_handle());
        }
        else
        {
            co_await io.wait_readable(driver.native_handle());
        }
    }
    catch (const std::system_error& error)
    {
        if (io.stopped() || ((!wake || !*wake) && (!timeout || !*timeout))
            || error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

task<void> close_after_error(tcp::stream& transport)
{
    return transport.close_gracefully();
}

#ifdef PACE_HAS_TLS
task<void> close_after_error(tls::stream& transport)
{
    co_await transport.shutdown_write();
    co_await with_deadline(
        deadline::after(std::chrono::milliseconds(100)),
        [&]() -> task<void>
        {
            std::array<std::byte, 4096> discarded{};
            std::size_t bytes = 0;
            while (bytes < 65536)
            {
                const auto read = co_await transport.read_some(discarded);
                if (read == 0)
                {
                    break;
                }
                bytes += read;
            }
        }
    );
}
#endif

template <class Transport>
task<void> finish_transport(
    Transport& transport,
    session& state,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{100}
)
{
    if (const auto error = state.protocol_failure(); error != wire::no_error)
    {
        try
        {
            co_await close_after_error(transport);
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): report the original protocol error
        {
        }
        transport.close();
        state.rethrow();
        throw http::protocol_error("HTTP/2 connection error " + std::to_string(error));
    }
    try
    {
        co_await transport.close_gracefully(timeout);
    }
    catch (const std::system_error& error)
    {
        const auto code = error.code();
        const bool reset = code == std::errc::connection_reset || code == std::errc::broken_pipe
                           || code == std::errc::connection_aborted
#ifdef _WIN32
                           || code == std::error_code(WSAECONNRESET, std::system_category())
                           || code == std::error_code(WSAECONNABORTED, std::system_category())
#endif
            ;
        // Once exchanges are complete, a reset during transport close cannot undo the peer's graceful GOAWAY.
        if (!reset || !state.streams.empty() || (state.server && (!state.goaway || state.peer_error != wire::no_error)))
        {
            throw;
        }
    }
}

template <class Stream>
task<std::vector<http::response>> exchange_impl(
    Stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds,
    std::string scheme
)
{
    session state(false, bounds);
    state.submit_batch(authority, requests, scheme);
    try
    {
        {
            auto driver = driver_for(transport);
            pump pending{state, driver, transport.context()};
            bool terminating = false;
            for (;;)
            {
                const bool progress = pending.step();
                if (state.protocol_failure() != wire::no_error && pending.drained())
                {
                    break;
                }
                if (state.completed == state.responses.size() && !terminating)
                {
                    check(wire::terminate_session(state.native, wire::no_error));
                    terminating = true;
                    continue;
                }
                if (terminating && pending.drained())
                {
                    break;
                }
                if (pending.eof)
                {
                    throw std::runtime_error("HTTP/2 truncated response");
                }
                if (!terminating && !wire::want_read(state.native) && pending.drained())
                {
                    throw std::runtime_error("HTTP/2 peer ended session before responses completed");
                }
                if (progress || (terminating && pending.drained()))
                {
                    co_await transport.context().yield();
                }
                else
                {
                    co_await wait_driver(transport.context(), driver, nullptr, false, &pending.timeout);
                }
            }
        }
        co_await finish_transport(transport, state);
    }
    catch (...)
    {
        transport.close();
        throw;
    }
    if (state.refused)
    {
        std::rethrow_exception(state.refused);
    }
    co_return std::move(state.responses);
}

template <class Driver>
task<void> pooled_impl(
    http::pool_connection& pool,
    session& state,
    Driver& driver,
    limits bounds,
    const std::string& scheme
)
{
    {
        pump pending{state, driver, pool.io};

        const http::reset_pool_wake reset(pool);

        bool wake = false;
        pool.wake = [&]
        {
            wake = true;
            wake_driver(pool.io, driver);
        };
        bool terminating = false;
        while (!pool.closing)
        {
            wake = false;
            pool.refresh();
            if (pool.closing)
            {
                break;
            }
            for (auto it = state.streams.begin(); it != state.streams.end();)
            {
                auto& [id, stream] = *it++;
                if (stream.wire_closed)
                {
                    if (stream.job->abandoned || stream.flow->input.empty())
                    {
                        state.discard_input(stream);
                        state.streams.erase(id);
                    }
                    else
                    {
                        state.return_credit(id, stream);
                    }
                    continue;
                }
                if (!stream.resetting && stream.job->abandoned)
                {
                    state.reset(id, stream, wire::cancel);
                }
                if (stream.resetting || !stream.flow)
                {
                    continue;
                }
                auto& flow = *stream.flow;
                state.return_credit(id, stream);
                if (std::exchange(flow.resume, false))
                {
                    if (flow.write_finished && flow.output.empty())
                    {
                        state.finish_data(id, stream);
                    }
                    if (std::exchange(flow.deferred, false))
                    {
                        check(wire::resume_data(state.native, id));
                    }
                }
            }
            if (pool.drain_requested)
            {
                state.stop_datagram_tunnels();
            }
            // Retiring the last wire-closed stream can make GOAWAY ready without any more socket activity.
            if (pool.drain_requested && pool.jobs.empty() && state.streams.empty() && !terminating)
            {
                check(wire::terminate_session(state.native, wire::no_error));
                terminating = true;
            }
            for (const auto& job : pool.jobs)
            {
                if (state.streams.size() >= bounds.max_concurrent_streams)
                {
                    break;
                }
                if (!job->submitted && !job->done && !job->abandoned && wire::can_submit(state.native))
                {
                    job->submit(
                        [&]
                        {
                            if (!job->outgoing.connect_protocol.empty() && !wire::extended_connect(state.native))
                            {
                                if (!state.peer_settings)
                                {
                                    return false;
                                }
                                throw std::invalid_argument("HTTP/2 peer did not enable extended CONNECT");
                            }
                            auto fields = state.prepare_request(job->authority, job->outgoing, scheme, job->flow.get());
                            state.open_request(job->outgoing, std::move(fields), 0, job);
                            return true;
                        }
                    );
                }
            }
            const bool progress = pending.step();
            if (state.goaway)
            {
                state.stop_datagram_tunnels();
                pool.retire();
            }
            pool.refresh();
            if (pending.eof
                || ((terminating || state.protocol_failure() != wire::no_error || !wire::want_read(state.native))
                    && pending.drained()))
            {
                break;
            }
            if (progress)
            {
                co_await pool.io.yield();
            }
            else
            {
                co_await wait_driver(pool.io, driver, &wake, false, &pending.timeout);
            }
        }
    }
}

template <class Stream>
task<void> pooled(http::pool_connection& pool, Stream transport, limits bounds, std::string scheme)
{
    session state(false, bounds);
    {
        auto driver = driver_for(transport);
        co_await pooled_impl(pool, state, driver, bounds, scheme);
    }
    co_await finish_transport(transport, state, pool.close_timeout);
}

task<void> pooled(http::pool_connection& pool, http::tunnel transport, limits bounds, std::string scheme)
{
    session state(false, bounds);
    tunnel_driver driver(transport);
    try
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                driver.group = &group;
                co_await pooled_impl(pool, state, driver, bounds, scheme);
                group.cancel();
            }
        );
    }
    catch (...)
    {
        transport.close();
        throw;
    }
    transport.close();
    if (const auto error = state.protocol_failure(); error != wire::no_error)
    {
        state.rethrow();
        throw http::protocol_error("HTTP/2 tunnel connection error " + std::to_string(error));
    }
}

template <class Driver>
task<void> drive_server(session& state, http::http_dispatch& dispatch, Driver& driver, limits bounds)
{
    pump pending{state, driver, dispatch.io};
    bool wake = false;
    dispatch.wake = [&]
    {
        if (!wake)
        {
            wake = true;
            wake_driver(dispatch.io, driver);
        }
    };
    pace::http::close_http_dispatch close{dispatch};
    for (;;)
    {
        wake = false;
        bool progress = false;
        if (dispatch.failure)
        {
            std::rethrow_exception(dispatch.failure);
        }
        while (!dispatch.completed.empty())
        {
            auto result = std::move(dispatch.completed.front());
            dispatch.completed.pop_front();
            const auto id = static_cast<int32_t>(result.id);
            state.buffered -= result.buffered_body;
            auto found = state.streams.find(id);
            if (found == state.streams.end() || found->second.resetting)
            {
                continue;
            }
            auto& stream = found->second;
            if (stream.wire_closed)
            {
                state.discard_input(stream);
                state.streams.erase(found);
                continue;
            }
            if (result.malformed_capsule)
            {
                state.reset(id, stream, wire::protocol_error);
            }
            else if (
                result.cancelled
                || (!result.error && stream.flow && stream.flow->datagram_protocol && !stream.incoming_complete)
            )
            {
                // HTTP/2 has no way to stop only the request direction.
                state.reset(id, stream, wire::cancel);
            }
            else if (result.tunnel_transport_failure)
            {
                state.reset(id, stream, wire::connect_error);
            }
            else if (result.error && stream.replied)
            {
                state.reset(id, stream, result.cancelled ? wire::cancel : wire::internal_error);
            }
            else if (!stream.flow || result.error)
            {
                if (stream.flow)
                {
                    stream.flow->discard_response();
                }
                state.respond(id, std::move(result.response));
            }
            progress = true;
        }
        if (std::exchange(dispatch.stream_activity, false))
        {
            for (auto& [id, stream] : state.streams)
            {
                if (!stream.flow || stream.resetting)
                {
                    continue;
                }
                auto& flow = *stream.flow;
                state.return_credit(id, stream);
                if (stream.wire_closed)
                {
                    continue;
                }
                if (flow.head)
                {
                    state.respond(id, std::move(*flow.head), true);
                    flow.head.reset();
                }
                if (std::exchange(flow.resume, false))
                {
                    if (flow.write_finished && flow.output.empty())
                    {
                        if (!flow.outgoing_trailers.empty())
                        {
                            try
                            {
                                auto remaining = bounds;
                                remaining.max_header_bytes -= stream.response_header_bytes;
                                remaining.max_header_fields -= stream.response_header_fields;
                                add_headers(stream.trailers, flow.outgoing_trailers, remaining, field_kind::trailer);
                                flow.outgoing_trailers.clear();
                            }
                            catch (const std::logic_error&)
                            {
                                state.reset(id, stream, wire::internal_error);
                                continue;
                            }
                        }
                        state.finish_data(id, stream);
                    }
                    if (std::exchange(flow.deferred, false))
                    {
                        check(wire::resume_data(state.native, id));
                    }
                }
            }
            progress = true;
        }
        while (!state.ready.empty()
               && dispatch.active < std::min(bounds.max_concurrent_handlers, bounds.max_concurrent_streams))
        {
            const auto id = state.ready.front();
            state.ready.pop_front();
            auto found = state.streams.find(id);
            if (found == state.streams.end() || found->second.resetting)
            {
                continue;
            }
            auto request = std::move(found->second.request);
            found->second.request.method = request.method;
            found->second.request.connect_protocol = request.connect_protocol;
            dispatch.start(id, std::move(request), found->second.flow, std::exchange(found->second.buffered, 0));
            progress = true;
        }
        progress = pending.step() || progress;
        if (state.goaway)
        {
            state.stop_datagram_tunnels();
        }
#ifdef PACE_HTTP2_NGHTTP2
        if (state.finish_quota_drain())
        {
            continue;
        }
#endif
        if (state.protocol_failure() != wire::no_error && pending.drained())
        {
            break;
        }
        if (pending.eof)
        {
            // TCP FIN closes only the peer's send direction. Preserve
            // complete requests and replies that fit existing credit.
            for (const auto& [id, stream] : state.streams)
            {
                (void)id;
                if (!stream.incoming_complete)
                {
                    throw http::protocol_error("HTTP/2 truncated request");
                }
            }
            if (state.streams.empty() && pending.drained())
            {
                break;
            }
        }
        else if ((state.goaway || !wire::want_read(state.native)) && state.streams.empty() && pending.drained())
        {
            break;
        }
        if (progress)
        {
            co_await dispatch.io.yield();
        }
        else if (!pending.eof && wire::want_read(state.native))
        {
            co_await wait_driver(dispatch.io, driver, &wake, false, &pending.timeout);
        }
        else if (pending.offset < pending.output.size() || !driver.drained())
        {
            // There can be no new TLS input or HTTP/2 WINDOW_UPDATE
            // after EOF; watching readability would spin indefinitely.
            if (!driver.write_wait())
            {
                throw http::protocol_error("HTTP/2 EOF blocked response output");
            }
            co_await wait_driver(dispatch.io, driver, &wake, true);
        }
        else if (dispatch.active)
        {
            bool reset = false;
            for (auto& [id, stream] : state.streams)
            {
                if (!stream.resetting && stream.flow && !stream.flow->output.empty()
                    && (wire::get_remote_window_size(state.native) <= 0
                        || wire::get_stream_remote_window_size(state.native, id) <= 0))
                {
                    state.reset(id, stream, wire::internal_error);
                    reset = true;
                }
            }
            if (!reset)
            {
                co_await dispatch.wait_completion();
            }
        }
        else
        {
            throw http::protocol_error("HTTP/2 EOF exhausted response flow control");
        }
    }
}

#ifdef PACE_HAS_TLS
task<void> serve_tunneled_tls(session& state, http::http_dispatch& dispatch, tls::stream& transport, limits bounds)
{
    auto duplex = relay_access::endpoint(transport);
    http::tunnel tunnel(duplex);
    tunnel_driver driver(tunnel);
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            driver.group = &group;
            co_await drive_server(state, dispatch, driver, bounds);
            group.cancel();
        }
    );
}
#endif

template <class Stream>
task<void> serve_impl(Stream transport, http::handler handle, limits bounds)
{
    session state(true, bounds);
    auto dispatch = std::make_shared<pace::http::http_dispatch>(
        transport.context(),
        std::move(handle),
        co_await this_task::cancellation()
    );
    state.dispatch = dispatch.get();
    dispatch->connect_tunnels = true;
    std::exception_ptr failure;
    try
    {
        if constexpr (std::same_as<Stream, tcp::stream>)
        {
            if (net::proxy_policy::pending(transport))
            {
                co_await transport.prepare_proxy_header();
            }
        }
        dispatch->connection = http::describe_connection(transport);
        auto drive = [&]() -> task<void>
        {
#ifdef PACE_HAS_TLS
            if constexpr (std::same_as<Stream, tls::stream>)
            {
                if (!tls::tls_driver::tcp_transport(transport))
                {
                    co_await serve_tunneled_tls(state, *dispatch, transport, bounds);
                    co_return;
                }
            }
#endif
            auto driver = driver_for(transport);
            co_await drive_server(state, *dispatch, driver, bounds);
        };
        co_await drive();
        co_await finish_transport(transport, state);
    }
    catch (...)
    {
        dispatch->close();
        transport.close();
        failure = std::current_exception();
    }
    dispatch->close();
    co_await dispatch->drain();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

template <class Stream>
task<void> isolated(Stream stream, http::handler handle, limits bounds)
{
    try
    {
        co_await serve_impl(std::move(stream), std::move(handle), bounds);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed peer only ends its connection
    {
        // One malformed/closed peer must not stop other connections.
    }
}
} // namespace

struct connection::impl : http::pool_connection
{
    std::string authority;
    channel<bool> finished;
    std::exception_ptr failure;

    impl(io_context& io, std::string name, limits bounds)
        : pool_connection(io)
        , authority(std::move(name))
        , finished(io, 1)
    {
        capacity = bounds.max_concurrent_streams;
        request_limit = bounds.max_requests_per_connection;
        body_limit = bounds.max_streamed_body_bytes;
    }

    template <class Transport>
    static std::shared_ptr<impl> start(Transport transport, std::string authority, limits bounds, std::string scheme)
    {
        if (authority.empty() || !valid_value(authority) || authority.find_first_of(" /\t") != std::string::npos)
        {
            throw std::invalid_argument("HTTP/2 requires an authority");
        }
        auto& io = transport.context();
        auto self = std::make_shared<impl>(io, std::move(authority), bounds);
        io.spawn(run(self, std::move(transport), bounds, std::move(scheme)));
        return self;
    }

    template <class Transport>
    static task<void> run(std::shared_ptr<impl> self, Transport transport, limits bounds, std::string scheme)
    {
        try
        {
            co_await task_access::bind(
                pooled(*self, std::move(transport), bounds, std::move(scheme)),
                self->stop.token()
            );
        }
        catch (...)
        {
            self->failure = std::current_exception();
        }
        self->retired = true;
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
        throw http::protocol_error(
            job->reschedule ? "HTTP/2 connection retired before request submission"
                            : "HTTP/2 connection closed before response"
        );
    }

    static task<void> upload(http::stream_exchange& flow, request_stream& body)
    {
        try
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
                throw std::length_error("HTTP/2 upload shorter than its declared length");
            }
            flow.finished = flow.write_finished = true;
            flow.resume = true;
            flow.wake();
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::operation_canceled || !flow.closed || !flow.eof)
            {
                throw;
            }
        }
    }

    static channel<http::response>& enable_streaming(
        const std::shared_ptr<impl>& self,
        http::pool_request& job,
        std::optional<std::size_t> content_length
    )
    {
        if (!job.outgoing.body.empty() || (self->body_limit && content_length > self->body_limit))
        {
            throw std::invalid_argument("invalid HTTP/2 streaming upload");
        }
        job.flow = std::make_shared<http::stream_exchange>(
            self->io,
            http::streaming_handler{},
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
            throw std::logic_error("HTTP/2 connection is unavailable on this context");
        }
        if (self->issued >= self->request_limit)
        {
            throw std::length_error("HTTP/2 connection request limit");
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

    static task<http::tunnel> connect_tunnel(std::shared_ptr<impl> self, http::request outgoing, bool datagrams = false)
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (outgoing.method != "CONNECT")
        {
            throw std::invalid_argument("HTTP/2 tunnel requires CONNECT");
        }
        auto job = std::make_shared<http::pool_request>(self->io, std::move(outgoing), self->authority);
        auto& response_head = enable_streaming(self, *job, {});
        job->flow->datagram_protocol = datagrams;
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        client_tunnel stream(self, job);
        const auto head = co_await response_head.receive();
        if (!head)
        {
            (void)co_await reply(job);
            throw http::protocol_error("HTTP/2 tunnel ended before its response head");
        }
        if (head->status >= 300)
        {
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "HTTP/2 CONNECT returned " + std::to_string(head->status)
            );
        }
        if (datagrams)
        {
            http::datagram_access::validate(*head, job->outgoing.connect_protocol != "connect-udp");
        }
        co_return http::tunnel::own(std::move(stream));
    }

    static task<http::datagram_tunnel> open_packets(std::shared_ptr<impl> self, http::request request)
    {
        http::datagram_access::prepare(request);
        auto stream = co_await connect_tunnel(std::move(self), std::move(request), true);
        co_return http::datagram_tunnel(std::move(stream));
    }

    static task<http::response> exchange(std::shared_ptr<impl> self, http::request message, request_stream body)
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (!body.receive && (body.upload || body.content_length || message.method == "CONNECT"))
        {
            throw std::invalid_argument("HTTP/2 streaming requires a response handler");
        }
        const auto job = std::make_shared<http::pool_request>(self->io, std::move(message), self->authority);
        if (body.receive)
        {
            enable_streaming(self, *job, body.content_length);
        }
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        try
        {
            if (!job->flow)
            {
                co_return co_await reply(job);
            }
            auto& flow = *job->flow;
            co_return co_await task_group::run(
                [&](task_group& group) -> task<http::response>
                {
                    flow.cancellation.link(group.token());
                    (void)group.spawn([&] { return task_access::bind(upload(flow, body), flow.cancellation.token()); });
                    auto head = co_await flow.response_head->receive();
                    if (head)
                    {
                        http::body_reader reader{[&flow] { return flow.read(); }, flow.trailers};
                        co_await body.receive(*head, reader);
                        while (!(co_await flow.read()).empty())
                        {
                        }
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
            throw;
        }
    }

    static task<void> drain(std::shared_ptr<impl> self, std::chrono::milliseconds timeout)
    {
        if (!self || io_context::current() != &self->io)
        {
            throw std::logic_error("HTTP/2 connection used outside its context");
        }
        if (timeout.count() < 0)
        {
            throw std::invalid_argument("negative HTTP/2 close timeout");
        }
        self->close_timeout = timeout;
        self->drain_requested = true;
        self->notify();
        (void)co_await self->finished.receive();
        if (self->failure)
        {
            std::rethrow_exception(self->failure);
        }
    }

    std::optional<std::size_t> body_limit;
    bool driver_finished = false;
};

connection::connection(http::tunnel transport, std::string authority, limits bounds, bool secure)
    : state_(impl::start(std::move(transport), std::move(authority), bounds, secure ? "https" : "http"))
{
}

connection::connection(tcp::stream transport, std::string authority, limits bounds)
    : state_(impl::start(std::move(transport), std::move(authority), bounds, "http"))
{
}

#ifdef PACE_HAS_TLS
connection::connection(tls::stream transport, std::string authority, limits bounds)
{
    if (transport.selected_protocol() != "h2")
    {
        throw std::invalid_argument("HTTP/2 requires TLS ALPN h2");
    }
    state_ = impl::start(std::move(transport), std::move(authority), bounds, "https");
}
#endif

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

task<http::response> connection::request(http::request outgoing, request_stream body)
{
    return impl::exchange(state_, std::move(outgoing), std::move(body));
}

task<http::tunnel> connection::open_tunnel(http::request outgoing)
{
    return impl::connect_tunnel(state_, std::move(outgoing));
}

task<http::datagram_tunnel> connection::open_datagrams(http::request outgoing)
{
    return impl::open_packets(state_, std::move(outgoing));
}

task<void> connection::close_gracefully()
{
    return close_gracefully(std::chrono::milliseconds{100});
}

task<void> connection::close_gracefully(std::chrono::milliseconds timeout)
{
    return impl::drain(state_, timeout);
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

task<std::vector<http::response>> async_exchange(
    tcp::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds
)
{
    return exchange_impl(std::move(transport), std::move(authority), std::move(requests), bounds, "http");
}

task<void> drive_pool(http::pool_connection& pool, tcp::stream transport, limits bounds)
{
    return pooled(pool, std::move(transport), bounds, "http");
}

task<void> drive_pool(http::pool_connection& pool, http::tunnel transport, limits bounds, bool secure)
{
    return pooled(pool, std::move(transport), bounds, secure ? "https" : "http");
}
#ifdef PACE_HAS_TLS
task<void> drive_pool(http::pool_connection& pool, tls::stream transport, limits bounds)
{
    if (transport.selected_protocol() != "h2")
    {
        throw http::protocol_error("HTTP/2 requires negotiated ALPN h2");
    }
    return pooled(pool, std::move(transport), bounds, "https");
}
#endif

task<void> serve_connection(tcp::stream transport, http::handler handle, limits bounds)
{
    return serve_impl(std::move(transport), std::move(handle), bounds);
}

task<void> serve(tcp::listener& listener, http::handler handle, limits bounds)
{
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            try
            {
                for (;;)
                {
                    (void)group.spawn(isolated(co_await listener.accept(), handle, bounds));
                }
            }
            catch (const std::system_error& error)
            {
                if (error.code() != std::errc::operation_canceled && error.code() != std::errc::bad_file_descriptor)
                {
                    throw;
                }
            }
        }
    );
}
#ifdef PACE_HAS_TLS
task<std::vector<http::response>> async_exchange(
    tls::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds
)
{
    if (transport.selected_protocol() != "h2")
    {
        throw std::runtime_error("HTTP/2 requires negotiated ALPN h2");
    }
    return exchange_impl(std::move(transport), std::move(authority), std::move(requests), bounds, "https");
}

task<void> serve_connection(tls::stream transport, http::handler handle, limits bounds)
{
    if (transport.selected_protocol() != "h2")
    {
        throw std::runtime_error("HTTP/2 requires negotiated ALPN h2");
    }
    return serve_impl(std::move(transport), std::move(handle), bounds);
}

namespace
{
task<void> secure_connection(tls::stream transport, http::handler handle, limits bounds)
{
    try
    {
        co_await transport.handshake();
        co_await serve_connection(std::move(transport), std::move(handle), bounds);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed peer only ends its connection
    {
        // A failed handshake or malformed peer must not stop the listener.
    }
}
} // namespace

task<void> serve(tcp::listener& listener, const tls::context& configuration, http::handler handle, limits bounds)
{
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            try
            {
                for (;;)
                {
                    (void)group.spawn(
                        secure_connection(tls::stream(co_await listener.accept(), configuration), handle, bounds)
                    );
                }
            }
            catch (const std::system_error& error)
            {
                if (error.code() != std::errc::operation_canceled && error.code() != std::errc::bad_file_descriptor)
                {
                    throw;
                }
            }
        }
    );
}
#endif
} // namespace pace::http2
#endif
