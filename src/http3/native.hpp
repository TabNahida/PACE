#pragma once

#include <pace/http3/protocol.hpp>

#include <algorithm>
#include <array>
#include <memory>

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
};

inline constexpr std::array<std::string_view, 6>
    pseudo_names{":method", ":scheme", ":authority", ":path", ":protocol", ":status"};

inline std::size_t pseudo_index(std::string_view name)
{
    return static_cast<std::size_t>(std::ranges::find(pseudo_names, name) - pseudo_names.begin());
}

// An initial request owns only regular fields in its header map. Keep pseudo-field presence separate
// from the value because even an empty or misplaced pseudo-field must be checked.
struct decoded_request
{
    std::array<std::string, pseudo_names.size() - 1> pseudo;
    http::header_map fields;
    std::size_t bytes = 0, count = 0;
    unsigned seen = 0;
    bool invalid = false, never_index_host = false;

    void add(std::string_view name, std::string_view value, bool never_index);
};

struct callbacks
{
    void (*headers)(void*, stream_id, http::header_map&&, bool) = nullptr;
    std::size_t (*data)(void*, stream_id, std::string_view) = nullptr;
    void (*end)(void*, stream_id) = nullptr;
    void (*consumed_output)(void*, stream_id, std::size_t) = nullptr;
    void (*reset)(void*, stream_id, std::uint64_t) = nullptr;
    void (*goaway)(void*, stream_id) = nullptr;
    void (*credit)(void*, stream_id, std::size_t) = nullptr;
    body_chunk (*body)(void*, stream_id) = nullptr;
    void (*request)(void*, stream_id, decoded_request&) = nullptr;
};

struct output
{
    std::array<std::string_view, 2> chunks{};
    stream_id id = -1;
    bool fin = false;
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

class engine
{
public:
    engine(bool server, limits bounds, void* user, callbacks events, bool datagrams = true);
    ~engine();
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;

    void bind(const std::array<stream_id, 3>& ids);
    void submit_informational(stream_id, const http::header_map&);
    void submit(stream_id, const http::header_map&, bool has_body);
    void submit_generated(stream_id, const response_head&, bool has_body);
    void submit_goaway(stream_id first_refused);
    void submit_priority(stream_id, std::string_view priority);
    bool settings_received() const noexcept;
    bool extended_connect() const noexcept;
    bool datagrams() const noexcept;
    bool blocked_input(stream_id) const;
    void peer_reset(stream_id);
    void stop_output(stream_id);
    void peer_bidi_limit(std::uint64_t);
    void open_request(stream_id);
    void establish_tunnel(stream_id);
    void close(stream_id, std::uint64_t code);
    std::size_t read(stream_id, std::string_view, bool fin);
    output write();
    void advance(stream_id, std::size_t);
    void resume(stream_id);
    void block(stream_id, bool);
    bool control_pending() const;

private:
    struct state;
    std::unique_ptr<state> state_;
};
} // namespace pace::http3::wire
