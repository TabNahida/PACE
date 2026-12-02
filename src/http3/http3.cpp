#include <pace/http3/protocol.hpp>
#include "http3/proxy_client.hpp"
#if defined(PACE_HAS_PROXY) && defined(PACE_QUIC_NATIVE)
#include <pace/quic/engine_impl.hpp>
#endif
#include <pace/runtime/ascii.hpp>
#include "http/dispatch.hpp"
#include "http/serve_group.hpp"
#include "http3/pool.hpp"
#include "quic/driver.hpp"
#ifdef PACE_HAS_HTTP3
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <deque>
#include <map>
#include <stdexcept>
#include <utility>

#include <nghttp3/nghttp3.h>
#include <openssl/rand.h>

namespace pace::http3
{
namespace
{
void check(nghttp3_ssize result)
{
    if (result < 0)
    {
        throw http::protocol_error(std::string("HTTP/3: ") + nghttp3_strerror(static_cast<int>(result)));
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

std::vector<nghttp3_nv> wire_headers(fields& headers)
{
    std::vector<nghttp3_nv> result;
    result.reserve(headers.size());
    for (auto& h : headers)
    {
        result.push_back(
            {reinterpret_cast<uint8_t*>(h.name.data()),
             reinterpret_cast<uint8_t*>(h.value.data()),
             h.name.size(),
             h.value.size(),
             static_cast<std::uint8_t>(h.never_index ? NGHTTP3_NV_FLAG_NEVER_INDEX : NGHTTP3_NV_FLAG_NONE)}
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
            throw std::length_error("HTTP/3 outbound header limit");
        }
        total += 32; // RFC 9114 SETTINGS_MAX_FIELD_SECTION_SIZE accounting.
        if (!valid_value(item.value) || item.name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - item.name.size())
        {
            throw std::length_error("HTTP/3 outbound header limit");
        }
        total += item.name.size() + item.value.size();
    }
    if (target.size() > bounds.max_header_fields)
    {
        throw std::length_error("HTTP/3 outbound header limit");
    }
    for (const auto& item : source)
    {
        auto name = ascii::to_lower(item.name);
        if (!valid_name(name) || !valid_value(item.value) || forbidden(name)
            || (name == "te" && item.value != "trailers")
            || (trailers && (name == "content-length" || name == "host" || name == "te")))
        {
            throw std::invalid_argument("invalid HTTP/3 header");
        }
        if (!trailers && (name == "content-length" || name == "host" || name == "content-type"))
        {
            continue;
        }
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::length_error("HTTP/3 outbound header limit");
        }
        total += 32;
        if (name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - name.size()
            || target.size() >= bounds.max_header_fields)
        {
            throw std::length_error("HTTP/3 outbound header limit");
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
                throw std::length_error("HTTP/3 combined header/trailer limit");
            }
            bytes += 32;
            if (++count > bounds.max_header_fields || field.name.size() > bounds.max_header_bytes - bytes
                || field.value.size() > bounds.max_header_bytes - bytes - field.name.size())
            {
                throw std::length_error("HTTP/3 combined header/trailer limit");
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
    std::size_t header_bytes = 0, header_fields = 0, result_index = 0;
    bool incoming_complete = false, trailer_block = false, final_status = false, supplied = false;
    bool replied = false;
};

struct transport_state
{
    quic::stream stream;
    std::uint64_t written = 0, acknowledged = 0;
    bool read_fin = false, write_fin = false, blocked = false;

    explicit transport_state(quic::stream value)
        : stream(std::move(value))
    {
    }

    bool readable() const
    {
        return !stream.is_unidirectional() || !stream.is_local();
    }

    bool writable() const
    {
        return !stream.is_unidirectional() || stream.is_local();
    }
};

struct session
{
    nghttp3_conn* native = nullptr;
    limits bounds;
    bool server;
    std::optional<int64_t> goaway;
    http::http_dispatch* dispatch = nullptr;
    std::map<int64_t, stream_state> streams;
    std::map<int64_t, transport_state> transports;
    std::deque<int64_t> ready;
    std::vector<http::response> responses;
    std::exception_ptr failure, refused;
    std::size_t accepted = 0, completed = 0;

    explicit session(bool is_server, limits value)
        : bounds(value)
        , server(is_server)
    {
        if (!bounds.max_header_bytes || !bounds.max_header_fields || !bounds.max_concurrent_streams
            || bounds.max_concurrent_streams > 10000 || !bounds.max_requests_per_connection
            || !bounds.max_concurrent_handlers || bounds.max_concurrent_handlers > 10000)
        {
            throw std::invalid_argument("invalid HTTP/3 limits");
        }
        nghttp3_callbacks callbacks{};
        callbacks.begin_headers = begin_headers;
        callbacks.recv_header = header;
        callbacks.begin_trailers = begin_trailers;
        callbacks.recv_trailer = header;
        callbacks.recv_data = data;
        callbacks.end_headers = [](nghttp3_conn*, int64_t id, int, void* pointer, void*)
        {
            return callback(
                pointer,
                [&](session& self)
                {
                    if (self.server && self.dispatch)
                    {
                        auto& stream = self.streams.at(id);
                        http::join_cookie_fields(stream.request.headers);
                        stream.flow = self.dispatch->select(stream.request, self.bounds.max_streamed_body_bytes);
                        if (stream.flow)
                        {
                            self.ready.push_back(id);
                        }
                    }
                }
            );
        };
        callbacks.acked_stream_data = [](nghttp3_conn*, int64_t id, uint64_t count, void* pointer, void*)
        {
            return callback(
                pointer,
                [&](session& self)
                {
                    auto it = self.streams.find(id);
                    if (it != self.streams.end() && it->second.flow && it->second.flow->offset)
                    {
                        auto& flow = *it->second.flow;
                        if (count > flow.offset)
                        {
                            throw http::protocol_error("HTTP/3 acknowledgement exceeds supplied body");
                        }
                        flow.offset -= static_cast<std::size_t>(count);
                        if (!flow.offset)
                        {
                            flow.release_output();
                        }
                    }
                }
            );
        };
        callbacks.end_stream = end_stream;
        callbacks.stop_sending = reset_stream;
        callbacks.reset_stream = reset_stream;
        callbacks.shutdown = shutdown;
        callbacks.rand = [](uint8_t* bytes, size_t length)
        {
            // nghttp3's random callback cannot report failures.
            if (RAND_bytes(bytes, static_cast<int>(length)) != 1)
            {
                std::terminate();
            }
        };
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.max_field_section_size = bounds.max_header_bytes;
        // Dynamic QPACK decoding is deliberately disabled. Static-table and
        // literal QPACK remain interoperable and avoid blocked-header buffering.
        settings.qpack_max_dtable_capacity = 0;
        settings.qpack_blocked_streams = 0;
        check(
            server ? nghttp3_conn_server_new(&native, &callbacks, &settings, nullptr, this)
                   : nghttp3_conn_client_new(&native, &callbacks, &settings, nullptr, this)
        );
        nghttp3_conn_set_max_concurrent_streams(native, bounds.max_concurrent_streams);
        if (server)
        {
            nghttp3_conn_set_max_client_streams_bidi(native, bounds.max_requests_per_connection);
        }
    }

    ~session()
    {
        nghttp3_conn_del(native);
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
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    void checked(nghttp3_ssize result)
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        check(result);
    }

    static int begin_headers(nghttp3_conn*, int64_t id, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                if (self.server)
                {
                    if (++self.accepted > self.bounds.max_requests_per_connection
                        || self.streams.size() >= self.bounds.max_concurrent_streams)
                    {
                        throw std::length_error("HTTP/3 connection stream limit");
                    }
                    self.streams[id].request.version = "HTTP/3";
                }
                auto& state = self.streams.at(id);
                state.trailer_block = false;
                if (!self.server)
                {
                    state.response.headers.clear();
                    state.response.status = 0;
                    state.response.version = "HTTP/3";
                    state.response.content_type.clear();
                }
            }
        );
    }

    static int begin_trailers(nghttp3_conn*, int64_t id, void* pointer, void*)
    {
        return callback(pointer, [&](session& self) { self.streams.at(id).trailer_block = true; });
    }

    static int header(
        nghttp3_conn*,
        int64_t id,
        int32_t,
        nghttp3_rcbuf* name,
        nghttp3_rcbuf* value,
        uint8_t flags,
        void* pointer,
        void*
    )
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(id);
                const auto key_bytes = nghttp3_rcbuf_get_buf(name);
                const auto text_bytes = nghttp3_rcbuf_get_buf(value);
                if (self.bounds.max_header_bytes - state.header_bytes < 32)
                {
                    throw std::length_error("HTTP/3 incoming header limit");
                }
                state.header_bytes += 32;
                if (key_bytes.len > self.bounds.max_header_bytes - state.header_bytes
                    || text_bytes.len > self.bounds.max_header_bytes - state.header_bytes - key_bytes.len
                    || ++state.header_fields > self.bounds.max_header_fields)
                {
                    throw std::length_error("HTTP/3 incoming header limit");
                }
                state.header_bytes += key_bytes.len + text_bytes.len;
                std::string key(reinterpret_cast<char*>(key_bytes.base), key_bytes.len);
                std::string text(reinterpret_cast<char*>(text_bytes.base), text_bytes.len);
                if (!valid_value(text) || forbidden(key))
                {
                    throw http::protocol_error("invalid HTTP/3 header");
                }
                const bool never_index = (flags & NGHTTP3_NV_FLAG_NEVER_INDEX) != 0;
                if (state.trailer_block)
                {
                    if (!valid_name(key) || key == "content-length" || key == "host" || key == "te")
                    {
                        throw http::protocol_error("invalid HTTP/3 trailer");
                    }
                    (state.flow    ? state.flow->trailers
                     : self.server ? state.request.trailers
                                   : state.response.trailers)
                        .push_back({std::move(key), std::move(text), never_index});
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
                    state.request.headers.push_back({"host", text, never_index});
                }
                else if (key == ":scheme" && self.server)
                {
                    if (text == "http")
                    {
                        state.request.connection = std::make_shared<http::connection_info>(
                            http::connection_info{.secure = true, .authority_default_port = 80}
                        );
                    }
                }
                else if (key == ":status" && !self.server)
                {
                    unsigned status = 0;
                    auto parsed = std::from_chars(text.data(), text.data() + text.size(), status);
                    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || text.size() != 3
                        || status < 100 || status > 599)
                    {
                        throw http::protocol_error("invalid HTTP/3 status");
                    }
                    state.response.status = status;
                    state.final_status = status >= 200;
                }
                else if (!key.starts_with(':'))
                {
                    if (!valid_name(key))
                    {
                        throw http::protocol_error("invalid HTTP/3 header name");
                    }
                    if (!self.server && key == "content-type")
                    {
                        state.response.content_type = text;
                    }
                    (self.server ? state.request.headers : state.response.headers)
                        .push_back({std::move(key), std::move(text), never_index});
                }
            }
        );
    }

    static int data(nghttp3_conn*, int64_t id, const uint8_t* bytes, size_t size, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(id);
                if (!self.server && state.response.status == 205 && size)
                {
                    throw http::protocol_error("HTTP/3 205 response must not contain a body");
                }
                if (state.flow)
                {
                    state.flow->append(bytes, size);
                    return;
                }
                auto& body = self.server ? state.request.body : state.response.body;
                if (size > self.bounds.max_body_bytes - body.size())
                {
                    throw std::length_error("HTTP/3 body limit");
                }
                body.append(reinterpret_cast<const char*>(bytes), size);
            }
        );
    }

    static int end_stream(nghttp3_conn*, int64_t id, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                auto& state = self.streams.at(id);
                if (state.incoming_complete)
                {
                    throw http::protocol_error("duplicate HTTP/3 stream completion");
                }
                state.incoming_complete = true;
                if (state.flow)
                {
                    state.flow->end_input();
                }
                else if (self.server)
                {
                    self.ready.push_back(id);
                }
                else
                {
                    if (!state.final_status)
                    {
                        throw http::protocol_error("HTTP/3 response lacks final status");
                    }
                    if (state.job)
                    {
                        state.job->complete(std::move(state.response));
                    }
                    else
                    {
                        self.responses.at(state.result_index) = std::move(state.response);
                    }
                    ++self.completed;
                }
            }
        );
    }

    static int reset_stream(nghttp3_conn*, int64_t id, uint64_t code, void* pointer, void*)
    {
        return callback(
            pointer,
            [&](session& self)
            {
                if (auto it = self.transports.find(id); it != self.transports.end())
                {
                    auto& wire = it->second;
                    wire.stream.reset(code);
                    // nghttp3 stops unknown unidirectional streams, including HTTP/3 GREASE.
                    if (!wire.writable() && code == NGHTTP3_H3_STREAM_CREATION_ERROR)
                    {
                        wire.read_fin = true;
                        return;
                    }
                }
                // This bounded batch API reports a refused/malformed stream as a
                // failed connection; it never returns a fabricated partial response.
                throw http::protocol_error("HTTP/3 stream rejected or malformed");
            }
        );
    }

    static int shutdown(nghttp3_conn*, int64_t id, void* pointer)
    {
        return callback(pointer, [&](session& self) { self.goaway = id; });
    }

    void reset(int64_t id, uint64_t code, const char* message)
    {
        if (auto found = streams.find(id); found != streams.end())
        {
            auto& state = found->second;
            if (state.flow)
            {
                state.flow->close();
            }
            if (!server && !state.incoming_complete)
            {
                auto error = std::make_exception_ptr(http::protocol_error(message));
                if (state.job)
                {
                    state.job->fail(std::move(error));
                }
                else
                {
                    refused = std::move(error);
                }
                ++completed;
            }
        }
        auto wire = transports.find(id);
        wire->second.stream.reset(code);
        const auto result = nghttp3_conn_close_stream(native, id, code);
        if (result != NGHTTP3_ERR_STREAM_NOT_FOUND)
        {
            checked(result);
        }
        std::erase(ready, id);
        streams.erase(id);
        transports.erase(wire);
    }

    void refuse_after_goaway(int64_t first_refused)
    {
        for (auto it = streams.lower_bound(first_refused); it != streams.end();)
        {
            const auto& [id, state] = *it++;
            if (!state.incoming_complete)
            {
                reset(id, NGHTTP3_H3_REQUEST_REJECTED, "HTTP/3 request refused by GOAWAY");
            }
        }
    }

    static nghttp3_ssize provide(
        nghttp3_conn* native,
        int64_t id,
        nghttp3_vec* vec,
        size_t count,
        uint32_t* flags,
        void* pointer,
        void*
    ) noexcept
    {
        auto& self = *static_cast<session*>(pointer);
        try
        {
            auto& state = self.streams.at(id);
            if (!count)
            {
                return 0;
            }
            if (state.flow && state.flow->started)
            {
                auto& flow = *state.flow;
                if (flow.finished)
                {
                    *flags |= NGHTTP3_DATA_FLAG_EOF;
                    return 0;
                }
                if (flow.output.empty() || flow.offset)
                {
                    flow.deferred = true;
                    return NGHTTP3_ERR_WOULDBLOCK;
                }
                flow.offset = flow.output.size();
                vec[0] = {reinterpret_cast<uint8_t*>(flow.output.data()), flow.output.size()};
                return 1;
            }
            *flags |= NGHTTP3_DATA_FLAG_EOF;
            if (state.supplied)
            {
                return 0;
            }
            state.supplied = true;
            if (!state.trailers.empty())
            {
                *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
                auto trailers = wire_headers(state.trailers);
                check(nghttp3_conn_submit_trailers(native, id, trailers.data(), trailers.size()));
            }
            if (state.outgoing.empty())
            {
                return 0;
            }
            vec[0] = {reinterpret_cast<uint8_t*>(state.outgoing.data()), state.outgoing.size()};
            return 1;
        }
        catch (...)
        {
            self.failure = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    task<void> initialize(transport_connection& connection)
    {
        std::array<int64_t, 3> ids{};
        for (auto& id : ids)
        {
            auto stream = co_await connection.open_stream(quic::stream_type::unidirectional);
            id = static_cast<int64_t>(stream.id());
            transports.try_emplace(id, std::move(stream));
        }
        checked(nghttp3_conn_bind_control_stream(native, ids[0]));
        checked(nghttp3_conn_bind_qpack_streams(native, ids[1], ids[2]));
    }

    void validate_batch(const std::string& authority, const std::vector<http::request>& requests)
    {
        if (authority.empty() || !valid_value(authority) || authority.find_first_of(" /\t") != std::string::npos)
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

    fields request_headers(const std::string& authority, const http::request& request)
    {
        if (request.method.empty() || !valid_name(ascii::to_lower(request.method)) || request.method == "CONNECT"
            || request.target.empty() || (request.target.front() != '/' && request.target != "*")
            || (request.target == "*" && request.method != "OPTIONS") || !valid_value(request.target)
            || request.target.find_first_of(" \t") != std::string::npos || request.body.size() > bounds.max_body_bytes)
        {
            throw std::invalid_argument("invalid HTTP/3 request");
        }
        fields headers{
            {":method", request.method},
            {":scheme", "https"},
            {":authority", authority},
            {":path", request.target},
            {"content-length", std::to_string(request.body.size())}
        };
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
            auto stream = pace::quic::quic_driver::try_open_stream(connection);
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
        state.result_index = index;
        state.job = job;
        state.request.method = request.method;
        state.outgoing = std::move(request.body);
        add_headers(state.trailers, request.trailers, bounds, true);
        auto wire = wire_headers(headers);
        const nghttp3_data_reader reader{provide};
        checked(nghttp3_conn_submit_request(
            native,
            id,
            wire.data(),
            wire.size(),
            state.outgoing.empty() && state.trailers.empty() ? nullptr : &reader,
            nullptr
        ));
    }

    void respond(int64_t id, http::response result, bool streaming = false)
    {
        auto& state = streams.at(id);
        if (result.status < 200 || result.status > 599 || result.body.size() > bounds.max_body_bytes
            || !valid_value(result.content_type))
        {
            throw std::invalid_argument("invalid HTTP/3 response");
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
            const auto* original = result.headers.find(http::header_names::content_type);
            headers.push_back(
                {"content-type", result.content_type, original != result.headers.end() && original->never_index}
            );
        }
        add_headers(headers, result.headers, bounds);
        if (!no_body)
        {
            state.outgoing = std::move(result.body);
            add_headers(state.trailers, result.trailers, bounds, true);
        }
        check_combined_headers(headers, state.trailers, bounds);
        auto wire = wire_headers(headers);
        const nghttp3_data_reader reader{provide};
        checked(nghttp3_conn_submit_response(
            native,
            id,
            wire.data(),
            wire.size(),
            (no_body || (!streaming && state.outgoing.empty() && state.trailers.empty())) ? nullptr : &reader
        ));
        state.replied = true;
    }

    bool receive(transport_connection& connection)
    {
        bool progress = false;
        while (auto stream = pace::quic::quic_driver::try_accept_stream(connection))
        {
            if ((!server && !stream->is_unidirectional()) || transports.size() >= bounds.max_concurrent_streams + 16)
            {
                throw http::protocol_error("HTTP/3 unexpected or excessive peer streams");
            }
            const auto id = static_cast<int64_t>(stream->id());
            transports.try_emplace(id, std::move(*stream));
            progress = true;
        }
        std::array<char, 16384> bytes{};
        for (auto it = transports.begin(); it != transports.end();)
        {
            auto& [id, wire] = *it++;
            if (!wire.stream.is_unidirectional() && pace::quic::quic_driver::is_reset(wire.stream))
            {
                reset(id, NGHTTP3_H3_REQUEST_CANCELLED, "HTTP/3 peer reset the request stream");
                progress = true;
                continue;
            }
            if (!wire.readable() || wire.read_fin)
            {
                continue;
            }
            // A busy stream must not starve control/QPACK or other requests.
            for (unsigned batch = 0; batch < 16; ++batch)
            {
                std::span<char> input(bytes);
                const auto found = streams.find(id);
                if (found != streams.end() && found->second.flow)
                {
                    // Several QUIC fragments may already be ready. Fill one bounded
                    // read so echo handlers don't wait for an ACK per fragment.
                    input = input.first(input.size() - found->second.flow->input.size());
                    if (input.empty())
                    {
                        break;
                    }
                }
                const auto size = pace::quic::quic_driver::try_read(wire.stream, pace::as_writable_bytes(input));
                if (!size)
                {
                    break;
                }
                const auto now = static_cast<nghttp3_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                 std::chrono::steady_clock::now().time_since_epoch()
                )
                                                                 .count());
                checked(
                    nghttp3_conn_read_stream2(native, id, reinterpret_cast<uint8_t*>(bytes.data()), *size, !*size, now)
                );
                // The transport extends QUIC receive credit when try_read consumes the
                // plaintext. QPACK dynamic decoding is disabled above.
                progress = true;
                if (!*size || wire.read_fin)
                {
                    wire.read_fin = true;
                    break;
                }
            }
        }
        return progress;
    }

    bool flush()
    {
        bool progress = false;
        for (auto& [id, wire] : transports)
        {
            if (wire.blocked)
            {
                checked(nghttp3_conn_unblock_stream(native, id));
                wire.blocked = false;
            }
        }
        for (unsigned batch = 0; batch < 256; ++batch)
        {
            std::array<nghttp3_vec, 16> vectors{};
            int64_t id = -1;
            int fin = 0;
            const auto count = nghttp3_conn_writev_stream(native, &id, &fin, vectors.data(), vectors.size());
            checked(count);
            if (id == -1)
            {
                break;
            }
            auto& wire = transports.at(id);
            bool all = true;
            std::size_t written = 0;
            for (nghttp3_ssize i = 0; i < count; ++i)
            {
                if (!vectors[i].len)
                {
                    continue;
                }
                const auto n = pace::quic::quic_driver::try_write(
                    wire.stream,
                    {reinterpret_cast<const std::byte*>(vectors[i].base), vectors[i].len}
                );
                written += n;
                if (n < vectors[i].len)
                {
                    all = false;
                    break;
                }
            }
            wire.written += written;
            checked(nghttp3_conn_add_write_offset(native, id, written));
            progress = progress || written != 0;
            if (all && fin)
            {
                wire.stream.finish_write();
                wire.write_fin = true;
                progress = true;
            }
            if (!all)
            {
                nghttp3_conn_block_stream(native, id);
                wire.blocked = true;
            }
        }
        return progress;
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

    void acknowledge()
    {
        for (auto it = transports.begin(); it != transports.end();)
        {
            auto& [id, wire] = *it;
            if (!wire.writable())
            {
                if (wire.read_fin)
                {
                    const auto result = nghttp3_conn_close_stream(native, id, NGHTTP3_H3_NO_ERROR);
                    if (result != NGHTTP3_ERR_STREAM_NOT_FOUND)
                    {
                        checked(result);
                    }
                    it = transports.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            const auto pending = pace::quic::quic_driver::pending_write_bytes(wire.stream);
            // Both QUIC backends retain send buffers through the contiguous ACK
            // frontier. nghttp3 retains body references until this frontier.
            const auto acknowledged = wire.written - pending;
            if (acknowledged > wire.acknowledged)
            {
                checked(nghttp3_conn_update_ack_offset(native, id, acknowledged));
                wire.acknowledged = acknowledged;
            }
            if (!wire.stream.is_unidirectional() && wire.read_fin && wire.write_fin && !pending)
            {
                checked(nghttp3_conn_close_stream(native, id, NGHTTP3_H3_NO_ERROR));
                streams.erase(id);
                it = transports.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
};

void require_h3(const transport_connection& transport)
{
    if (transport.selected_protocol() != "h3")
    {
        throw std::invalid_argument("HTTP/3 requires negotiated ALPN h3");
    }
}

task<void> isolated(transport_connection connection, http::handler handle, limits bounds)
{
    try
    {
        co_await serve_connection(std::move(connection), std::move(handle), bounds);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed peer only ends its connection
    {
        // A malformed peer does not stop the listener.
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
    try
    {
        co_await state.initialize(transport);
        state.responses.resize(requests.size());
        std::size_t next = 0;
        for (;;)
        {
            bool progress = state.completed < state.responses.size() && state.receive(transport);
            if (const auto limit = state.goaway)
            {
                state.refuse_after_goaway(*limit);
                if (next < requests.size())
                {
                    state.refused = std::make_exception_ptr(http::protocol_error("HTTP/3 peer ended session"));
                    state.completed += requests.size() - next;
                    next = requests.size();
                }
            }
            else
            {
                progress = state.submit(transport, authority, requests, next) || progress;
            }
            progress = state.flush() || progress;
            state.acknowledge();
            if (state.completed == state.responses.size() && (!handoff || state.streams.empty() || rejected()))
            {
                break;
            }
            if (progress)
            {
                co_await transport.context().yield();
            }
            else
            {
                co_await pace::quic::quic_driver::wait_events(transport);
            }
        }
        if (state.refused)
        {
            std::rethrow_exception(state.refused);
        }
        co_return std::move(state.responses);
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::connection_aborted || !rejected())
        {
            transport.close(NGHTTP3_H3_INTERNAL_ERROR);
            throw;
        }
    }
    catch (...)
    {
        transport.close(NGHTTP3_H3_INTERNAL_ERROR);
        throw;
    }
    co_return std::move(state.responses);
}

// A plain function keeps the callback temporary out of the coroutine frame that may later
// throw (MSVC x86 can destroy such a temporary again while unwinding).
io_context::timer_handle wake_at(transport_connection& transport, std::chrono::steady_clock::time_point deadline)
{
    return transport.context().call_at(deadline, [&transport] { pace::quic::quic_driver::wake(transport); });
}

task<bool> run_server(session& state, transport_connection& transport, http::handler handle, bool handoff)
{
    require_h3(transport);
    const auto& bounds = state.bounds;
    bool dispatched = false;
    bool accepted = false;
    bool lingering = false;
    auto dispatch = std::make_shared<pace::http::http_dispatch>(
        transport.context(),
        std::move(handle),
        co_await this_task::cancellation()
    );
    state.dispatch = handoff ? nullptr : dispatch.get();
    std::exception_ptr failure;
    dispatch->wake = [&] { pace::quic::quic_driver::wake(transport); };
    pace::http::close_http_dispatch close{*dispatch};
    try
    {
        co_await state.initialize(transport);
        for (;;)
        {
            // Once the handoff request is dispatched, leave subsequent incoming
            // streams in QUIC's accept queue, even while the response is awaiting ACK.
            bool progress = (!handoff || !dispatched) && state.receive(transport);
            if (dispatch->failure)
            {
                std::rethrow_exception(dispatch->failure);
            }
            while (!dispatch->completed.empty())
            {
                auto result = std::move(dispatch->completed.front());
                dispatch->completed.pop_front();
                auto found = state.streams.find(result.id);
                if (found == state.streams.end())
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
                    state.reset(result.id, NGHTTP3_H3_INTERNAL_ERROR, "HTTP/3 streamed response interrupted");
                }
                else if (!stream.flow || result.error)
                {
                    if (stream.flow)
                    {
                        stream.flow->discard_response();
                    }
                    accepted = result.response.status >= 200 && result.response.status < 300;
                    state.respond(result.id, std::move(result.response));
                }
                progress = true;
            }
            if (std::exchange(dispatch->stream_activity, false))
            {
                for (auto& [id, stream] : state.streams)
                {
                    if (!stream.flow)
                    {
                        continue;
                    }
                    auto& flow = *stream.flow;
                    flow.credit = 0;
                    if (flow.head && (!flow.suppress || flow.finished))
                    {
                        state.respond(id, std::move(*flow.head), true);
                        flow.head.reset();
                    }
                    if (std::exchange(flow.resume, false) && std::exchange(flow.deferred, false))
                    {
                        check(nghttp3_conn_resume_stream(state.native, id));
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
                dispatched = true;
                auto request = std::move(found->second.request);
                found->second.request.method = request.method;
                progress = true;
#ifdef PACE_HAS_NATIVE_TLS
                // RFC 8470: 0-RTT can be replayed, so only safe methods may act on it. Handlers and
                // gateways see early requests through request.early_data, as on HTTP/1.
                if (auto transport = state.transports.find(id); transport != state.transports.end())
                {
                    request.early_data = transport->second.stream.received_early_data();
                }
#endif
                const bool safe = request.method == "GET" || request.method == "HEAD" || request.method == "OPTIONS";
                if ((request.early_data || request.header("Early-Data") == "1") && !safe)
                {
                    if (found->second.flow)
                    {
                        found->second.flow->finish();
                    }
                    state.respond(id, http::response{.status = 425, .body = "Too Early\n"});
                    continue;
                }
                dispatch->start(id, std::move(request), found->second.flow);
            }
            progress = state.flush() || progress;
            state.acknowledge();
            if (handoff && dispatched && state.streams.empty())
            {
                if (!accepted)
                {
                    // The response is queued, but its FIN may still need a retransmission that
                    // closing now would cancel. Wait for the client to close, for a short while.
                    lingering = true;
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                    auto timer = wake_at(transport, deadline);
                    while (std::chrono::steady_clock::now() < deadline)
                    {
                        co_await pace::quic::quic_driver::wait_events(transport);
                    }
                }
                break;
            }
            if (progress)
            {
                co_await transport.context().yield();
            }
            else
            {
                co_await pace::quic::quic_driver::wait_events(transport);
            }
        }
    }
    catch (const std::system_error& error)
    {
        transport.close(NGHTTP3_H3_NO_ERROR);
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
        transport.close(NGHTTP3_H3_INTERNAL_ERROR);
        failure = std::current_exception();
    }
    dispatch->close();
    co_await dispatch->drain();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    co_return accepted;
}
} // namespace

template <class Transport>
static task<void> drive_pool_impl(http::pool_connection& pool, Transport& transport, limits bounds)
{
    struct close_connection
    {
        Transport& connection;

        explicit close_connection(Transport& transport)
            : connection(transport)
        {
        }

        close_connection(const close_connection&) = delete;
        close_connection& operator=(const close_connection&) = delete;

        ~close_connection()
        {
            connection.close(NGHTTP3_H3_NO_ERROR);
        }
    } close{transport};

    require_h3(transport);
    session state(false, bounds);
    co_await state.initialize(transport);

    const http::reset_pool_wake reset(pool);

    pool.wake = [&] { pace::quic::quic_driver::wake(transport); };
    while (!pool.closing)
    {
        pool.refresh();
        if (pool.closing)
        {
            break;
        }
        bool progress = state.receive(transport);
        if (const auto limit = state.goaway)
        {
            pool.retire();
            state.refuse_after_goaway(*limit);
        }
        for (auto it = state.streams.begin(); it != state.streams.end();)
        {
            const auto& [id, stream] = *it++;
            if (stream.job->abandoned && !stream.job->done)
            {
                state.reset(id, NGHTTP3_H3_REQUEST_CANCELLED, "HTTP/3 request cancelled");
                progress = true;
            }
        }
        for (const auto& job : pool.jobs)
        {
            if (!job->submitted && !job->done && !job->abandoned)
            {
                if (!job->submit(
                        [&]
                        {
                            auto headers = state.request_headers(job->authority, job->outgoing);
                            auto stream = pace::quic::quic_driver::try_open_stream(transport);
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
        progress = state.flush() || progress;
        state.acknowledge();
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
            co_await pace::quic::quic_driver::wait_events(transport);
        }
    }
}

task<void> drive_pool(http::pool_connection& pool, transport_connection transport, limits bounds)
{
    co_await drive_pool_impl(pool, transport, bounds);
}

handed_off_connection::handed_off_connection(transport_connection connection, std::vector<quic::stream> retained)
    : transport(std::move(connection))
    , retained_(std::move(retained))
{
}

#ifdef PACE_HAS_PROXY
template <class Result, class Work>
static task<Result> with_proxy_transport(
    io_context& io,
    const quic::context& trust,
    proxy::address target,
    const proxy::chain& route,
    Work work
)
{
    auto association = co_await route.associate();

    struct stop_receiving
    {
        task_group& group;

        explicit stop_receiving(task_group& tasks)
            : group(tasks)
        {
        }

        stop_receiving(const stop_receiving&) = delete;
        stop_receiving& operator=(const stop_receiving&) = delete;

        ~stop_receiving()
        {
            group.cancel();
        }
    };

    // The UDP relay carries only this QUIC connection. Preserve the origin name for TLS and remote DNS.
#ifdef PACE_QUIC_NATIVE
    struct policies : quic::default_policies
    {
        using packet_io = quic::io::injected;
    };

    quic::io::injected port{
        association.local_endpoint(),
        [&](std::span<const std::byte> data, const udp::endpoint&, const udp::packet_info&)
        { return association.send_to(data, target); }
    };
    quic::basic_connection<policies> transport(io, trust, std::move(port));
    udp::endpoint logical_peer{"127.0.0.1", target.port};
    co_return co_await with_task_group(
        [&](task_group& group) -> task<Result>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await association.receive_from();
                        if (packet.target.port == target.port)
                        {
                            transport.inject(as_bytes(packet.data), logical_peer);
                        }
                    }
                }
            );
            co_await transport.connect(logical_peer, target.host);
            stop_receiving stop{group};
            co_return co_await work(transport);
        }
    );
#else
    // These backends own their UDP sockets. A context-local loopback socket connects one to the association.
    udp::socket bridge(io, {"127.0.0.1", 0});
    std::optional<udp::endpoint> client;
    co_return co_await with_task_group(
        [&](task_group& group) -> task<Result>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await bridge.receive();
                        if (!client)
                        {
                            client = packet.sender;
                        }
                        if (packet.sender.address == client->address && packet.sender.port == client->port)
                        {
                            co_await association.send_to(as_bytes(packet.data), target);
                        }
                    }
                }
            );
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await association.receive_from();
                        if (client && packet.target.port == target.port)
                        {
                            co_await bridge.send(std::move(packet.data), *client);
                        }
                    }
                }
            );
            auto transport = co_await quic::connect(io, trust, bridge.local_endpoint(), target.host);
            stop_receiving stop{group};
            co_return co_await work(transport);
        }
    );
#endif
}

task<http::response> fetch_proxied(
    io_context& io,
    const quic::context& trust,
    proxy::address target,
    std::string authority,
    http::request request,
    limits bounds
)
{
    co_return co_await with_proxy_transport<http::response>(
        io,
        trust,
        std::move(target),
        *bounds.proxy,
        [&](auto& transport) -> task<http::response>
        {
            session state(false, bounds);
            std::vector<http::request> requests;
            requests.push_back(std::move(request));
            auto replies = co_await run_client(state, transport, std::move(authority), std::move(requests), false);
            transport.close(NGHTTP3_H3_NO_ERROR);
            co_return std::move(replies.front());
        }
    );
}

task<void> drive_pool_proxied(
    http::pool_connection& pool,
    const quic::context& trust,
    proxy::address target,
    const proxy::chain& route,
    limits bounds
)
{
    co_await with_proxy_transport<void>(
        pool.io,
        trust,
        std::move(target),
        route,
        [&](auto& transport) { return drive_pool_impl(pool, transport, bounds); }
    );
}

#endif
task<std::vector<http::response>> async_exchange(
    transport_connection transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds
)
{
    session state(false, bounds);
    auto responses = co_await run_client(state, transport, std::move(authority), std::move(requests), false);
    transport.close(NGHTTP3_H3_NO_ERROR);
    co_return responses;
}

task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport,
    std::string authority,
    http::request request,
    limits bounds
)
{
    session state(false, bounds);
    std::vector<http::request> requests;
    requests.push_back(std::move(request));
    auto replies = co_await run_client(state, transport, std::move(authority), std::move(requests), true);
    auto& response = replies.front();
    std::optional<handed_off_connection> next;
    if (response.status >= 200 && response.status < 300)
    {
        next = handed_off_connection(std::move(transport), state.take_streams());
    }
    else
    {
        transport.close(NGHTTP3_H3_NO_ERROR);
    }
    co_return std::make_pair(std::move(response), std::move(next));
}

task<void> serve_connection(transport_connection transport, http::handler handle, limits bounds)
{
    session state(true, bounds);
    co_await run_server(state, transport, std::move(handle), false);
}

task<std::optional<handed_off_connection>> serve_for_handoff(
    transport_connection transport,
    http::handler handle,
    limits bounds
)
{
    bounds.max_requests_per_connection = std::min<std::size_t>(bounds.max_requests_per_connection, 1);
    session state(true, bounds);
    if (co_await run_server(state, transport, std::move(handle), true))
    {
        co_return handed_off_connection(std::move(transport), state.take_streams());
    }
    transport.close(NGHTTP3_H3_NO_ERROR);
    co_return std::nullopt;
}

task<void> serve(transport_listener& listener, http::handler handle, limits bounds)
{
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            for (;;)
            {
                try
                {
                    (void)group.spawn(isolated(co_await quic::quic_driver::accept(listener), handle, bounds));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor)
                    {
                        co_return;
                    }
                    // accept includes the TLS handshake. A failed peer must not stop
                    // the listener, while an actual engine failure must propagate.
                    if (error.code() == std::errc::protocol_error || error.code() == std::errc::connection_aborted
                        || error.code() == std::errc::timed_out)
                    {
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
} // namespace pace::http3
#endif
