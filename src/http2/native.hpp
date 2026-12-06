#pragma once

#include <pace/http2/protocol.hpp>
#include "http2/frame.hpp"
#include "http2/hpack.hpp"

namespace pace::http2
{
struct limits;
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
inline constexpr std::uint32_t data_flag_eof = 1;
inline constexpr std::uint32_t data_flag_no_end_stream = 2;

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

inline constexpr int settings_header_table_size = 1;
inline constexpr int settings_enable_push = 2;
inline constexpr int settings_max_concurrent_streams = 3;
inline constexpr int settings_initial_window_size = 4;
inline constexpr int settings_max_frame_size = 5;
inline constexpr int settings_max_header_list_size = 6;
inline constexpr int settings_enable_connect_protocol = 8;
inline constexpr int settings_no_rfc7540_priorities = 9;

inline constexpr int hcat_request = 0;
inline constexpr int hcat_headers = 1;
inline constexpr int err_callback_failure = -1;
inline constexpr int err_deferred = -2;

struct session;

struct frame
{
    frame_header hd{};

    struct
    {
        int cat = hcat_headers;
    } headers{};

    struct
    {
        std::uint32_t error_code = 0;
    } goaway{};
};

struct setting
{
    int settings_id;
    std::uint32_t value;
};

struct data_source
{
    void* ptr = nullptr;
};

struct data_provider
{
    data_source source;
    std::ptrdiff_t (*read_callback)(
        session*,
        std::int32_t,
        std::uint8_t*,
        std::size_t,
        std::uint32_t*,
        data_source*,
        void*
    ) = nullptr;
    // Owned by the application stream until the native stream closes.
    std::string_view buffered{};
};

using frame_callback = int (*)(session*, const frame*, void*);
using header_callback = int (*)(session*, const frame*, http::header_map&, std::size_t, void*);
using indexed_callback = int (*)(session*, const frame*, std::span<indexed_field>&, std::size_t, void*);
using data_callback = int (*)(session*, std::uint8_t, std::int32_t, const std::uint8_t*, std::size_t, void*);
using close_callback = int (*)(session*, std::int32_t, std::uint32_t, void*);

session* create(
    bool server,
    const limits& bounds,
    void* context,
    frame_callback begin,
    header_callback header,
    data_callback chunk,
    frame_callback received,
    close_callback closed,
    indexed_callback indexed = nullptr
);
void del(session* state);
const char* strerror(int code);
std::uint32_t get_next_stream_id(const session* state);
std::int32_t get_remote_window_size(const session* state);
std::int32_t get_stream_remote_window_size(const session* state, std::int32_t id);
bool can_submit(const session* state);
std::uint32_t peer_concurrency_limit(const session* state);
bool extended_connect(const session* state);
std::uint32_t connection_error(const session* state);
bool want_read(const session* state);
bool want_write(session* state);
std::ptrdiff_t mem_recv(session* state, const std::uint8_t* input, std::size_t size);
void take_output(session* state, std::string& output);
void check_timeout(session* state, std::chrono::steady_clock::time_point now);
int terminate_session(session* state, std::uint32_t error);
bool output_blocked(const session* state);
int set_connection_receive_window(session* state, std::uint32_t size);
int consume_connection(session* state, std::size_t size);
int consume_stream(session* state, std::int32_t id, std::size_t size);
int resume_data(session* state, std::int32_t id);
void mark_data_finished(session* state, std::int32_t id);
int submit_settings(session* state, std::uint8_t flags, const setting* entries, std::size_t count);
int submit_request(session* state, http::header_map fields, const data_provider* provider);
int submit_informational(session* state, std::int32_t id, const http::header_map& fields);
int submit_response(
    session* state,
    std::int32_t id,
    const http::header_map& fields,
    const data_provider* provider,
    hpack_encoding* cached = nullptr
);
int submit_trailer(session* state, std::int32_t id, http::header_map fields);
int submit_rst_stream(session* state, std::uint8_t flags, std::int32_t id, std::uint32_t error);
} // namespace pace::http2::wire
