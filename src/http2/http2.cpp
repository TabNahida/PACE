#include <pace/http2/protocol.hpp>
#include <pace/runtime/ascii.hpp>
#include "http/dispatch.hpp"
#include "http/serve_group.hpp"
#include "http2/pool.hpp"
#include "tls/protocol_driver.hpp"
#ifdef PACE_HAS_HTTP2
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstring>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>

#include <nghttp2/nghttp2.h>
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

void check(int result)
{
    if (result < 0)
    {
        throw std::runtime_error(std::string("HTTP/2: ") + nghttp2_strerror(result));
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

std::vector<nghttp2_nv> wire_headers(fields& headers)
{
    std::vector<nghttp2_nv> result;
    for (auto& h : headers)
    {
        result.push_back(
            {reinterpret_cast<uint8_t*>(h.name.data()),
             reinterpret_cast<uint8_t*>(h.value.data()),
             h.name.size(),
             h.value.size(),
             NGHTTP2_NV_FLAG_NONE}
        );
    }
    return result;
}

void add_headers(fields& target, const fields& source, limits bounds, bool trailers = false)
{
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
            || (name == "te" && item.value != "trailers")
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
        target.push_back({std::move(name), item.value});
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
    std::size_t offset = 0, header_bytes = 0, header_fields = 0, result_index = 0;
    bool incoming_complete = false, trailer_block = false, final_status = false, replied = false, resetting = false;
};

struct session
{
    nghttp2_session* native = nullptr;
    limits bounds;
    bool server;
    http::http_dispatch* dispatch = nullptr;
    std::map<int32_t, stream_state> streams;
    std::deque<int32_t> ready;
    std::vector<http::response> responses;
    std::exception_ptr failure, refused;
    std::size_t accepted = 0, completed = 0;
    bool goaway = false;

    explicit session(bool is_server, limits value)
        : bounds(value)
        , server(is_server)
    {
        if (!bounds.max_header_bytes || !bounds.max_header_fields || !bounds.max_concurrent_streams
            || bounds.max_concurrent_streams > 10000 || !bounds.max_requests_per_connection
            || !bounds.max_concurrent_handlers || bounds.max_concurrent_handlers > 10000)
        {
            throw std::invalid_argument("invalid HTTP/2 limits");
        }
        nghttp2_session_callbacks* callbacks = nullptr;
        check(nghttp2_session_callbacks_new(&callbacks));
        nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, begin_headers);
        nghttp2_session_callbacks_set_on_header_callback(callbacks, header);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, data);
        nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, frame);
        nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, closed);
        nghttp2_option* options = nullptr;
        const auto allocated = nghttp2_option_new(&options);
        if (allocated < 0)
        {
            nghttp2_session_callbacks_del(callbacks);
            check(allocated);
        }
        nghttp2_option_set_no_auto_window_update(options, 1);
        const int result = server ? nghttp2_session_server_new2(&native, callbacks, this, options)
                                  : nghttp2_session_client_new(&native, callbacks, this);
        nghttp2_option_del(options);
        nghttp2_session_callbacks_del(callbacks);
        check(result);
        try
        {
            nghttp2_settings_entry settings[] = {
                {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, static_cast<uint32_t>(bounds.max_concurrent_streams)},
                {NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE,
                 static_cast<uint32_t>(std::min<std::size_t>(bounds.max_header_bytes, UINT32_MAX))},
                {NGHTTP2_SETTINGS_ENABLE_PUSH, 0}
            };
            check(nghttp2_submit_settings(native, NGHTTP2_FLAG_NONE, settings, server ? 2 : 3));
        }
        catch (...)
        {
            nghttp2_session_del(native);
            throw;
        }
    }

    ~session()
    {
        nghttp2_session_del(native);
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
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
    }

    void rethrow()
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    static int begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                if (self.server && frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                {
                    if (++self.accepted > self.bounds.max_requests_per_connection
                        || self.streams.size() >= self.bounds.max_concurrent_streams)
                    {
                        throw std::length_error("HTTP/2 connection stream limit");
                    }
                    auto& state = self.streams[frame->hd.stream_id];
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
                state.trailer_block = frame->headers.cat == NGHTTP2_HCAT_HEADERS && (self.server || state.final_status);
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

    static int header(
        nghttp2_session*,
        const nghttp2_frame* frame,
        const uint8_t* name,
        size_t name_length,
        const uint8_t* value,
        size_t value_length,
        uint8_t,
        void* pointer
    )
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(frame->hd.stream_id);
                if (self.bounds.max_header_bytes - state.header_bytes < 32)
                {
                    throw std::length_error("HTTP/2 incoming header limit");
                }
                state.header_bytes += 32;
                if (name_length
                        > self.bounds.max_header_bytes - std::min(state.header_bytes, self.bounds.max_header_bytes)
                    || value_length > self.bounds.max_header_bytes - state.header_bytes - name_length
                    || ++state.header_fields > self.bounds.max_header_fields)
                {
                    throw std::length_error("HTTP/2 incoming header limit");
                }
                state.header_bytes += name_length + value_length;
                std::string key(reinterpret_cast<const char*>(name), name_length);
                std::string text(reinterpret_cast<const char*>(value), value_length);
                if (!valid_value(text) || forbidden(key))
                {
                    throw std::runtime_error("invalid HTTP/2 header");
                }
                if (state.trailer_block)
                {
                    if (key.starts_with(':') || key == "content-length" || key == "host" || key == "te")
                    {
                        throw std::runtime_error("invalid HTTP/2 trailer");
                    }
                    (state.flow    ? state.flow->trailers
                     : self.server ? state.request.trailers
                                   : state.response.trailers)
                        .push_back({std::move(key), std::move(text)});
                }
                else if (key == ":method" && self.server)
                {
                    state.request.method = text;
                }
                else if (key == ":path" && self.server)
                {
                    state.request.target = text;
                }
                else if (key == ":authority" && self.server)
                {
                    state.request.headers.push_back({"host", text});
                }
                else if (key == ":status" && !self.server)
                {
                    unsigned status = 0;
                    auto parsed = std::from_chars(text.data(), text.data() + text.size(), status);
                    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || text.size() != 3
                        || status < 100 || status > 599)
                    {
                        throw std::runtime_error("invalid HTTP/2 response status");
                    }
                    state.response.status = status;
                    state.final_status = status >= 200;
                }
                else if (!key.starts_with(':'))
                {
                    if (!valid_name(key))
                    {
                        throw std::runtime_error("invalid HTTP/2 header name");
                    }
                    if (!self.server && key == "content-type")
                    {
                        state.response.content_type = text;
                    }
                    (self.server ? state.request.headers : state.response.headers)
                        .push_back({std::move(key), std::move(text)});
                }
            }
        );
    }

    static int data(nghttp2_session*, uint8_t, int32_t id, const uint8_t* bytes, size_t size, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(id);
                if (!self.server && state.response.status == 205 && size != 0)
                {
                    throw std::runtime_error("HTTP/2 205 response must not contain a body");
                }
                if (self.server)
                {
                    check(nghttp2_session_consume_connection(self.native, size));
                    if (!state.flow)
                    {
                        check(nghttp2_session_consume_stream(self.native, id, size));
                    }
                }
                if (state.flow)
                {
                    state.flow->append(bytes, size);
                    return;
                }
                auto& body = self.server ? state.request.body : state.response.body;
                if (size > self.bounds.max_body_bytes - body.size())
                {
                    throw std::length_error("HTTP/2 body limit");
                }
                body.append(reinterpret_cast<const char*>(bytes), size);
            }
        );
    }

    static int frame(nghttp2_session*, const nghttp2_frame* frame, void* pointer)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                if (frame->hd.type == NGHTTP2_GOAWAY)
                {
                    self.goaway = true;
                    if (frame->goaway.error_code != NGHTTP2_NO_ERROR)
                    {
                        throw std::runtime_error("HTTP/2 peer reported a connection error");
                    }
                }
                if (self.server && frame->hd.type == NGHTTP2_HEADERS && frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                {
                    auto& state = self.streams.at(frame->hd.stream_id);
                    state.flow = self.dispatch->select(state.request, self.bounds.max_body_bytes);
                    if (state.flow)
                    {
                        self.ready.push_back(frame->hd.stream_id);
                    }
                }
                if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA)
                    && (frame->hd.flags & NGHTTP2_FLAG_END_STREAM))
                {
                    auto& state = self.streams.at(frame->hd.stream_id);
                    state.incoming_complete = true;
                    if (state.flow)
                    {
                        state.flow->end_input();
                    }
                    else if (self.server)
                    {
                        self.ready.push_back(frame->hd.stream_id);
                    }
                }
            }
        );
    }

    static int closed(nghttp2_session*, int32_t id, uint32_t error, void* pointer)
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
                if (!self.server)
                {
                    auto& state = found->second;
                    if (error != NGHTTP2_NO_ERROR || !state.incoming_complete || !state.final_status)
                    {
                        auto failure = std::make_exception_ptr(
                            http::protocol_error(
                                error == NGHTTP2_REFUSED_STREAM ? "HTTP/2 request refused"
                                                                : "HTTP/2 stream reset or incomplete response"
                            )
                        );
                        if (state.job)
                        {
                            state.job->fail(std::move(failure));
                        }
                        else if (error == NGHTTP2_REFUSED_STREAM && self.goaway)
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
                if (found->second.flow)
                {
                    found->second.flow->close();
                }
                std::erase(self.ready, id);
                self.streams.erase(found);
            }
        );
    }

    void reset(int32_t id, stream_state& stream, uint32_t code)
    {
        check(nghttp2_submit_rst_stream(native, NGHTTP2_FLAG_NONE, id, code));
        stream.resetting = true;
        if (stream.flow)
        {
            stream.flow->close();
        }
    }

    static ssize_t provide(
        nghttp2_session* native,
        int32_t id,
        uint8_t* buffer,
        size_t length,
        uint32_t* flags,
        nghttp2_data_source* source,
        void* pointer
    ) noexcept
    {
        auto& self = *static_cast<session*>(pointer);
        try
        {
            auto& state = *static_cast<stream_state*>(source->ptr);
            if (state.flow && state.flow->started)
            {
                auto& flow = *state.flow;
                if (flow.output.empty())
                {
                    if (!flow.finished)
                    {
                        flow.deferred = true;
                        return NGHTTP2_ERR_DEFERRED;
                    }
                    *flags |= NGHTTP2_DATA_FLAG_EOF;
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
                return static_cast<ssize_t>(count);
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
                *flags |= NGHTTP2_DATA_FLAG_EOF;
                if (!state.trailers.empty())
                {
                    *flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
                    auto headers = wire_headers(state.trailers);
                    check(nghttp2_submit_trailer(native, id, headers.data(), headers.size()));
                }
            }
            return static_cast<ssize_t>(count);
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
    }

    void submit(const std::string& authority, std::vector<http::request> requests, const std::string& scheme)
    {
        if (authority.empty() || !valid_value(authority) || authority.find_first_of(" /\t") != std::string::npos)
        {
            throw std::invalid_argument("HTTP/2 requires an authority");
        }
        if (requests.empty() || requests.size() > bounds.max_concurrent_streams
            || requests.size() > bounds.max_requests_per_connection)
        {
            throw std::invalid_argument("HTTP/2 batch exceeds configured stream limit");
        }
        responses.resize(requests.size());
        for (std::size_t i = 0; i < requests.size(); ++i)
        {
            submit_one(authority, requests[i], scheme, i, {});
        }
    }

    void submit_one(
        const std::string& authority,
        http::request& request,
        const std::string& scheme,
        std::size_t index,
        const std::shared_ptr<http::pool_request>& job
    )
    {
        if (request.method.empty() || !valid_name(ascii::to_lower(request.method)) || request.method == "CONNECT"
            || request.target.empty() || (request.target.front() != '/' && request.target != "*")
            || (request.target == "*" && request.method != "OPTIONS") || !valid_value(request.target)
            || request.target.find_first_of(" \t") != std::string::npos || request.body.size() > bounds.max_body_bytes)
        {
            throw std::invalid_argument("invalid HTTP/2 request");
        }
        fields headers{
            {":method", request.method},
            {":scheme", scheme},
            {":authority", authority},
            {":path", request.target},
            {"content-length", std::to_string(request.body.size())}
        };
        // Preserve the request content type; it is not generated by request.
        for (const auto& h : request.headers)
        {
            if (ascii::to_lower(h.name) == "content-type")
            {
                headers.push_back({"content-type", h.value});
            }
        }
        add_headers(headers, request.headers, bounds);
        fields trailers;
        add_headers(trailers, request.trailers, bounds, true);
        check_combined_headers(headers, trailers, bounds);
        auto wire = wire_headers(headers);
        // Reserve the predicted client stream id so the provider's state has
        // a stable address before the first mem_send call.
        const auto predicted = static_cast<int32_t>(nghttp2_session_get_next_stream_id(native));
        auto& state = streams[predicted];
        state.job = job;
        state.result_index = index;
        state.request.method = request.method;
        state.outgoing = std::move(request.body);
        state.trailers = std::move(trailers);
        nghttp2_data_provider provider{};
        provider.source.ptr = &state;
        provider.read_callback = provide;
        const auto id = nghttp2_submit_request(
            native,
            nullptr,
            wire.data(),
            wire.size(),
            state.outgoing.empty() && state.trailers.empty() ? nullptr : &provider,
            nullptr
        );
        check(id);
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
        const bool no_body =
            state.request.method == "HEAD" || result.status == 204 || result.status == 205 || result.status == 304;
        fields headers{{":status", std::to_string(result.status)}};
        const auto length = streaming ? state.flow->declared : std::optional(result.body.size());
        if (result.status != 204 && result.status != 304 && (length || result.status == 205))
        {
            headers.push_back({"content-length", std::to_string(result.status == 205 ? 0 : length.value_or(0))});
        }
        if (!result.content_type.empty())
        {
            headers.push_back({"content-type", result.content_type});
        }
        add_headers(headers, result.headers, bounds);
        if (!no_body)
        {
            state.outgoing = std::move(result.body);
            add_headers(state.trailers, result.trailers, bounds, true);
        }
        check_combined_headers(headers, state.trailers, bounds);
        auto wire = wire_headers(headers);
        nghttp2_data_provider provider{};
        provider.source.ptr = &state;
        provider.read_callback = provide;
        check(nghttp2_submit_response(
            native,
            id,
            wire.data(),
            wire.size(),
            (no_body || (!streaming && state.outgoing.empty() && state.trailers.empty())) ? nullptr : &provider
        ));
        state.replied = true;
    }

    // Copy nghttp2-owned frame data before the next mem_send call. Batching
    // reduces syscall/TLS-record overhead. The 64 KiB batching threshold may
    // be exceeded by the final frame; protocol/message limits bound that frame.
    std::string output()
    {
        std::string bytes;
        while (bytes.size() < std::size_t{64} * 1024)
        {
            const uint8_t* data = nullptr;
            const auto size = nghttp2_session_mem_send(native, &data);
            rethrow();
            if (size < 0)
            {
                check(static_cast<int>(size));
            }
            if (!size)
            {
                break;
            }
            bytes.append(reinterpret_cast<const char*>(data), static_cast<std::size_t>(size));
        }
        return bytes;
    }

    void receive(std::span<const char> input)
    {
        const auto count =
            nghttp2_session_mem_recv(native, reinterpret_cast<const uint8_t*>(input.data()), input.size());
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

// The driver alone touches nghttp2 and the transport. Its stable input and
// pending-output buffers also satisfy OpenSSL's WANT_* retry requirements.
template <class Driver>
struct pump
{
    session& state;
    Driver& driver;
    std::array<char, 16384> input{};
    std::string output;
    std::size_t offset = 0;
    bool eof = false;

    pump(session& value, Driver& transport)
        : state(value)
        , driver(transport)
    {
    }

    bool step(bool receive = true)
    {
        bool progress = driver.progress();
        // A TLS read that needs a write must be retried before new SSL writes.
        if (!eof && receive && driver.read_allowed())
        {
            for (unsigned attempt = 0; attempt < 16; ++attempt)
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
            }
        }
        if (offset == output.size())
        {
            output = state.output();
            offset = 0;
        }
        if (offset < output.size() && driver.write_allowed())
        {
            const auto count = driver.write(std::string_view(output).substr(offset));
            offset += count;
            progress = progress || count != 0;
        }
        return driver.progress() || progress;
    }

    bool drained() const
    {
        return offset == output.size() && !nghttp2_session_want_write(state.native) && driver.drained();
    }
};

template <class Driver>
task<void> wait_driver(io_context& io, Driver& driver, const bool* wake = nullptr, bool output_only = false)
{
    try
    {
        if (!output_only && driver.either_wait())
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
        if (io.stopped() || !wake || !*wake || error.code() != std::errc::operation_canceled)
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
    state.submit(std::move(authority), std::move(requests), std::move(scheme));
    try
    {
        {
            auto driver = driver_for(transport);
            pump pending{state, driver};
            bool terminating = false;
            for (;;)
            {
                const bool progress = pending.step();
                if (state.completed == state.responses.size() && !terminating)
                {
                    check(nghttp2_session_terminate_session(state.native, NGHTTP2_NO_ERROR));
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
                if (!terminating && !nghttp2_session_want_read(state.native))
                {
                    throw std::runtime_error("HTTP/2 peer ended session before responses completed");
                }
                if (progress || (terminating && pending.drained()))
                {
                    co_await transport.context().yield();
                }
                else
                {
                    co_await wait_driver(transport.context(), driver);
                }
            }
        }
        co_await transport.close_gracefully();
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

template <class Stream>
task<void> pooled(http::pool_connection& pool, Stream transport, limits bounds, std::string scheme)
{
    session state(false, bounds);
    {
        auto driver = driver_for(transport);
        pump pending{state, driver};
        bool wake = false;
        pool.wake = [&]
        {
            wake = true;
            pool.io.cancel(driver.native_handle());
        };
        while (!pool.closing)
        {
            wake = false;
            pool.refresh();
            if (pool.closing)
            {
                break;
            }
            for (auto& [id, stream] : state.streams)
            {
                if (!stream.resetting && stream.job->abandoned)
                {
                    state.reset(id, stream, NGHTTP2_CANCEL);
                }
            }
            for (const auto& job : pool.jobs)
            {
                if (!job->submitted)
                {
                    job->submit(
                        [&]
                        {
                            state.submit_one(job->authority, job->outgoing, scheme, 0, job);
                            return true;
                        }
                    );
                }
            }
            const bool progress = pending.step();
            if (state.goaway)
            {
                pool.retire();
            }
            pool.refresh();
            if (pending.eof || (!nghttp2_session_want_read(state.native) && pending.drained()))
            {
                break;
            }
            if (progress)
            {
                co_await pool.io.yield();
            }
            else
            {
                co_await wait_driver(pool.io, driver, &wake);
            }
        }
        pool.wake = {};
    }
    co_await transport.close_gracefully();
}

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
    std::exception_ptr failure;
    try
    {
        {
            auto driver = driver_for(transport);
            pump pending{state, driver};
            bool wake = false;
            dispatch->wake = [&]
            {
                if (!wake)
                {
                    wake = true;
                    transport.context().cancel(driver.native_handle());
                }
            };
            pace::http::close_http_dispatch close{*dispatch};
            for (;;)
            {
                wake = false;
                bool progress = false;
                if (dispatch->failure)
                {
                    std::rethrow_exception(dispatch->failure);
                }
                while (!dispatch->completed.empty())
                {
                    auto result = std::move(dispatch->completed.front());
                    dispatch->completed.pop_front();
                    const auto id = static_cast<int32_t>(result.id);
                    auto found = state.streams.find(id);
                    if (found == state.streams.end() || found->second.resetting)
                    {
                        continue;
                    }
                    auto& stream = found->second;
                    if (result.error && !stream.flow)
                    {
                        std::rethrow_exception(result.error);
                    }
                    if (result.error && stream.replied)
                    {
                        state.reset(id, stream, NGHTTP2_INTERNAL_ERROR);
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
                if (std::exchange(dispatch->stream_activity, false))
                {
                    for (auto& [id, stream] : state.streams)
                    {
                        if (!stream.flow || stream.resetting)
                        {
                            continue;
                        }
                        auto& flow = *stream.flow;
                        if (flow.credit)
                        {
                            check(nghttp2_session_consume_stream(state.native, id, std::exchange(flow.credit, 0)));
                        }
                        if (flow.head && (!flow.suppress || flow.finished))
                        {
                            state.respond(id, std::move(*flow.head), true);
                            flow.head.reset();
                        }
                        if (std::exchange(flow.resume, false) && std::exchange(flow.deferred, false))
                        {
                            check(nghttp2_session_resume_data(state.native, id));
                        }
                    }
                    progress = true;
                }
                while (!state.ready.empty()
                       && dispatch->active < std::min(bounds.max_concurrent_handlers, bounds.max_concurrent_streams))
                {
                    const auto id = state.ready.front();
                    state.ready.pop_front();
                    auto found = state.streams.find(id);
                    if (found == state.streams.end())
                    {
                        continue;
                    }
                    auto request = std::move(found->second.request);
                    found->second.request.method = request.method;
                    dispatch->start(id, std::move(request), found->second.flow);
                    progress = true;
                }
                progress = pending.step() || progress;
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
                else if (
                    ((state.goaway && state.streams.empty()) || !nghttp2_session_want_read(state.native))
                    && pending.drained()
                )
                {
                    break;
                }
                if (progress)
                {
                    co_await transport.context().yield();
                }
                else if (!pending.eof)
                {
                    co_await wait_driver(transport.context(), driver, &wake);
                }
                else if (pending.offset < pending.output.size() || !driver.drained())
                {
                    // There can be no new TLS input or HTTP/2 WINDOW_UPDATE
                    // after EOF; watching readability would spin indefinitely.
                    if (!driver.write_wait())
                    {
                        throw http::protocol_error("HTTP/2 EOF blocked response output");
                    }
                    co_await wait_driver(transport.context(), driver, &wake, true);
                }
                else if (dispatch->active)
                {
                    bool reset = false;
                    for (auto& [id, stream] : state.streams)
                    {
                        if (!stream.resetting && stream.flow && !stream.flow->output.empty()
                            && (nghttp2_session_get_remote_window_size(state.native) <= 0
                                || nghttp2_session_get_stream_remote_window_size(state.native, id) <= 0))
                        {
                            state.reset(id, stream, NGHTTP2_INTERNAL_ERROR);
                            reset = true;
                        }
                    }
                    if (!reset)
                    {
                        co_await dispatch->wait_completion();
                    }
                }
                else
                {
                    throw http::protocol_error("HTTP/2 EOF exhausted response flow control");
                }
            }
        }
        co_await transport.close_gracefully();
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

#ifdef PACE_HAS_PROXY
task<std::vector<http::response>> async_exchange(
    proxy::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds,
    bool secure
)
{
    if (secure && transport.selected_protocol() != "h2")
    {
        throw std::runtime_error("HTTP/2 requires negotiated ALPN h2");
    }
    session state(false, bounds);
    state.submit(std::move(authority), std::move(requests), secure ? "https" : "http");
    std::array<char, 16384> input{};
    for (;;)
    {
        for (auto output = state.output(); !output.empty(); output = state.output())
        {
            co_await pace::write(transport, std::move(output));
        }
        if (state.completed == state.responses.size())
        {
            break;
        }
        auto count = co_await transport.read_some(as_writable_bytes(std::span(input)));
        if (!count)
        {
            throw std::runtime_error("HTTP/2 truncated response");
        }
        state.receive(std::span(input).first(count));
    }
    check(nghttp2_session_terminate_session(state.native, NGHTTP2_NO_ERROR));
    co_await pace::write(transport, state.output());
    co_await transport.close_gracefully();
    co_return std::move(state.responses);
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
