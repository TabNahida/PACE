#pragma once

#ifdef PACE_HTTP2_NGHTTP2
#include <pace/http2/protocol.hpp>

#include <nghttp2/nghttp2.h>

namespace pace::http2::wire
{
inline constexpr auto continuation = NGHTTP2_CONTINUATION;
inline constexpr auto ping = NGHTTP2_PING;
inline constexpr auto rst_stream = NGHTTP2_RST_STREAM;
inline constexpr auto flag_end_headers = NGHTTP2_FLAG_END_HEADERS;
inline constexpr auto enhance_your_calm = NGHTTP2_ENHANCE_YOUR_CALM;
inline constexpr auto settings_timeout = NGHTTP2_SETTINGS_TIMEOUT;
using frame_header = nghttp2_frame_hd;
inline constexpr auto cancel = NGHTTP2_CANCEL;
inline constexpr auto data = NGHTTP2_DATA;
inline constexpr auto data_flag_eof = NGHTTP2_DATA_FLAG_EOF;
inline constexpr auto data_flag_no_end_stream = NGHTTP2_DATA_FLAG_NO_END_STREAM;
inline constexpr auto err_callback_failure = NGHTTP2_ERR_CALLBACK_FAILURE;
inline constexpr auto err_deferred = NGHTTP2_ERR_DEFERRED;
inline constexpr auto flag_end_stream = NGHTTP2_FLAG_END_STREAM;
inline constexpr auto flag_ack = NGHTTP2_FLAG_ACK;
inline constexpr auto settings = NGHTTP2_SETTINGS;
inline constexpr auto flag_none = NGHTTP2_FLAG_NONE;
inline constexpr auto goaway = NGHTTP2_GOAWAY;
inline constexpr auto hcat_headers = NGHTTP2_HCAT_HEADERS;
inline constexpr auto hcat_request = NGHTTP2_HCAT_REQUEST;
inline constexpr auto headers = NGHTTP2_HEADERS;
inline constexpr auto internal_error = NGHTTP2_INTERNAL_ERROR;
inline constexpr auto connect_error = NGHTTP2_CONNECT_ERROR;
inline constexpr auto no_error = NGHTTP2_NO_ERROR;
inline constexpr auto protocol_error = NGHTTP2_PROTOCOL_ERROR;
inline constexpr auto nv_flag_no_index = NGHTTP2_NV_FLAG_NO_INDEX;
inline constexpr auto settings_initial_window_size = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE;
inline constexpr auto settings_header_table_size = NGHTTP2_SETTINGS_HEADER_TABLE_SIZE;
inline constexpr auto settings_enable_connect_protocol = NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL;
inline constexpr auto settings_no_rfc7540_priorities = NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES;
inline constexpr auto nv_flag_none = NGHTTP2_NV_FLAG_NONE;
inline constexpr auto refused_stream = NGHTTP2_REFUSED_STREAM;
inline constexpr auto settings_enable_push = NGHTTP2_SETTINGS_ENABLE_PUSH;
inline constexpr auto settings_max_concurrent_streams = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS;
inline constexpr auto settings_max_header_list_size = NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE;
using data_provider = nghttp2_data_provider2;
using data_source = nghttp2_data_source;
using frame = nghttp2_frame;
using header_field = nghttp2_nv;
using session = nghttp2_session;

inline constexpr auto consume_connection = ::nghttp2_session_consume_connection;
inline constexpr auto consume_stream = ::nghttp2_session_consume_stream;
inline constexpr auto del = ::nghttp2_session_del;
inline constexpr auto get_next_stream_id = ::nghttp2_session_get_next_stream_id;
inline constexpr auto get_remote_window_size = ::nghttp2_session_get_remote_window_size;
inline constexpr auto get_stream_remote_window_size = ::nghttp2_session_get_stream_remote_window_size;
inline constexpr auto mem_recv = ::nghttp2_session_mem_recv2;
inline constexpr auto mem_send = ::nghttp2_session_mem_send2;
inline constexpr auto resume_data = ::nghttp2_session_resume_data;
inline constexpr auto terminate_session = ::nghttp2_session_terminate_session;
inline constexpr auto want_read = ::nghttp2_session_want_read;
inline constexpr auto want_write = ::nghttp2_session_want_write;
using setting = nghttp2_settings_entry;
inline constexpr auto strerror = ::nghttp2_strerror;
inline constexpr auto submit_rst_stream = ::nghttp2_submit_rst_stream;
inline constexpr auto submit_settings = ::nghttp2_submit_settings;

inline bool can_submit(session* state)
{
    return nghttp2_session_check_request_allowed(state) != 0;
}

inline int set_connection_receive_window(session* state, std::uint32_t size)
{
    return nghttp2_session_set_local_window_size(state, flag_none, 0, static_cast<std::int32_t>(size));
}

inline bool extended_connect(session* state)
{
    return nghttp2_session_get_remote_settings(state, NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL) != 0;
}

inline std::uint32_t connection_error(const session*)
{
    return 0;
}

inline std::vector<header_field> make_wire_fields(const http::header_map& headers)
{
    std::vector<header_field> result;
    result.reserve(headers.size());
    // The submission functions copy these strings. nghttp2_nv also serves the no-copy APIs.
    for (const auto& h : headers)
    {
        result.push_back(
            {reinterpret_cast<std::uint8_t*>(const_cast<char*>(h.name.data())),
             reinterpret_cast<std::uint8_t*>(const_cast<char*>(h.value.data())),
             h.name.size(),
             h.value.size(),
             static_cast<std::uint8_t>(
                 h.never_index || h.name == "authorization" || h.name == "proxy-authorization" || h.name == "cookie"
                         || h.name == "set-cookie"
                     ? nv_flag_no_index
                     : nv_flag_none
             )}
        );
    }
    return result;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): keep the native backend's consuming interface
inline auto submit_request(session* state, http::header_map fields, const data_provider* body)
{
    const auto headers = make_wire_fields(fields);
    return nghttp2_submit_request2(state, nullptr, headers.data(), headers.size(), body, nullptr);
}

inline auto submit_response(session* state, std::int32_t id, const http::header_map& fields, const data_provider* body)
{
    const auto headers = make_wire_fields(fields);
    return nghttp2_submit_response2(state, id, headers.data(), headers.size(), body);
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): keep the native backend's consuming interface
inline auto submit_trailer(session* state, std::int32_t id, http::header_map fields)
{
    const auto headers = make_wire_fields(fields);
    return nghttp2_submit_trailer(state, id, headers.data(), headers.size());
}

inline session* create(
    bool server,
    const limits& bounds,
    void* context,
    nghttp2_on_begin_headers_callback begin,
    nghttp2_on_header_callback header,
    nghttp2_on_data_chunk_recv_callback data,
    nghttp2_on_frame_recv_callback frame_received,
    nghttp2_on_stream_close_callback closed,
    nghttp2_on_begin_frame_callback begin_frame,
    nghttp2_before_frame_send_callback before_send
)
{
    nghttp2_session_callbacks* callbacks = nullptr;
    auto result = nghttp2_session_callbacks_new(&callbacks);
    if (result < 0)
    {
        throw std::runtime_error(nghttp2_strerror(result));
    }
    nghttp2_session_callbacks_set_on_begin_frame_callback(callbacks, begin_frame);
    nghttp2_session_callbacks_set_before_frame_send_callback(callbacks, before_send);
    nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, begin);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, header);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, data);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, frame_received);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, closed);
    nghttp2_option* options = nullptr;
    result = nghttp2_option_new(&options);
    if (result < 0)
    {
        nghttp2_session_callbacks_del(callbacks);
        throw std::runtime_error(nghttp2_strerror(result));
    }
    nghttp2_option_set_no_auto_window_update(options, 1);
    nghttp2_option_set_builtin_recv_extension_type(options, NGHTTP2_PRIORITY_UPDATE);
    nghttp2_option_set_max_deflate_dynamic_table_size(options, bounds.max_dynamic_table_bytes);
    nghttp2_option_set_max_outbound_ack(options, bounds.max_queued_control_frames);
    nghttp2_option_set_max_continuations(options, bounds.max_header_block_frames - 1);
    session* state = nullptr;
    result = server ? nghttp2_session_server_new2(&state, callbacks, context, options)
                    : nghttp2_session_client_new2(&state, callbacks, context, options);
    nghttp2_option_del(options);
    nghttp2_session_callbacks_del(callbacks);
    if (result < 0)
    {
        throw std::runtime_error(nghttp2_strerror(result));
    }
    return state;
}
} // namespace pace::http2::wire
#else
#include "http2/native.hpp"
#endif
