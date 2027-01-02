#include <pace/http1/protocol.hpp>
#include <pace/net/relay.hpp>
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif
#include <pace/runtime/ascii.hpp>
#include "gateway/listener.hpp"
#include "gateway/worker_balance.hpp"
#include "http/body_writer.hpp"
#include "http/date.hpp"
#include "http/handler_failure.hpp"
#include "http/header_storage.hpp"
#include "http/hop_fields.hpp"
#include "http/multiplex_fields.hpp"
#include "http/proxy_route.hpp"
#include "http/request_cache.hpp"
#include "http/request_transport.hpp"
#include "http/response_body_buffer.hpp"
#include "http/serve_group.hpp"
#include "http/url.hpp"
#include "http1/buffered_response.hpp"
#include "http1/client_access.hpp"
#include "http1/forwarded_head.hpp"
#include "http1/header_scan.hpp"
#include "http1/reason_phrase.hpp"
#include "http1/socket_deadline.hpp"
#include "http1/upgrade.hpp"
#include "net/gather_write.hpp"
#include "net/proxy_protocol.hpp"
#include "net/read_storage.hpp"
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "runtime/idle_cache.hpp"
#include "runtime/indexed_timer_queue.hpp"
#include "runtime/inline.hpp"
#include "runtime/profiling.hpp"
#include "runtime/resource_limits.hpp"
#include "runtime/socket_io.hpp"
#include "tls/protocol_driver.hpp"
#include "websocket/upgrade.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/uio.h>
#endif

namespace pace::http1
{
using http::buffered_response_start;
using http::connection_info;
using http::describe_connection;
using http::drain_signal;
using http::handler;
using http::header_field;
using http::header_map;
using http::header_names;
using http::protocol_error;
using http::request;
using http::response;
using http::response_head_handler;
using http::serve_group;
using http::streamed_response_handler;
using http::tunnel;
namespace http_url = http::http_url;

namespace
{
// A malformed or over-limit message from the peer. A server answers it with `status`; a streaming handler reading
// the request body sees it as the http::protocol_error it derives from.
struct parse_failure : http::protocol_error
{
    unsigned status;

    explicit parse_failure(unsigned value)
        : http::protocol_error(
              value == 413 || value == 431 ? std::errc::message_size : std::errc::protocol_error,
              "invalid or oversized HTTP/1 message (" + std::to_string(value) + ")"
          )
        , status(value)
    {
    }
};

using ascii::iequals;

std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool token_char(unsigned char c) noexcept
{
    return http::multiplex_fields::token_characters[c];
}

bool valid_token(std::string_view text) noexcept
{
    return !text.empty() && std::all_of(text.begin(), text.end(), token_char);
}

using header_scan::valid_value;

struct framing
{
    std::optional<std::size_t> length;
    std::optional<std::uint64_t> representation_length;
    bool chunked = false;
    bool keep_alive = false;
    bool close_named = false, keep_alive_named = false;
    // The request carries Expect: 100-continue (RFC 9110 section 10.1.1).
    bool expect_continue = false;
    // The first Early-Data field is "1", independent of TLS early bytes.
    bool early_data = false;
    // The request carries an Upgrade field. A response that does not switch protocols closes the connection, so
    // that an intermediary which tunnels after any Upgrade request has nothing left to forward on it.
    bool upgrade = false;
    // Proof for the current head only. Never retained by the wire cache.
    bool site_host = false;
    std::vector<std::string> connection_fields;

    [[nodiscard]] bool nominates(std::string_view name) const
    {
        return (close_named && iequals(name, "close")) || (keep_alive_named && iequals(name, "keep-alive"))
               || std::ranges::any_of(connection_fields, [&](const auto& token) { return iequals(token, name); });
    }
};

bool forbidden_trailer(std::string_view name)
{
    constexpr std::string_view forbidden[]{
        "content-length",
        "transfer-encoding",
        "host",
        "connection",
        "trailer",
        "te",
        "upgrade",
        "expect",
        "authorization",
        "proxy-authorization",
        "proxy-authenticate",
        "www-authenticate",
        "cookie",
        "set-cookie",
        "content-type",
        "content-encoding",
        "content-range",
        "cache-control",
        "max-forwards",
        "range"
    };
    return std::any_of(std::begin(forbidden), std::end(forbidden), [&](auto value) { return iequals(name, value); });
}

template <class Visit>
void visit_tokens(std::string_view value, Visit&& visit)
{
    for (;;)
    {
        const auto comma = value.find(',');
        auto token = trim(value.substr(0, comma));
        if (!valid_token(token))
        {
            throw parse_failure{400};
        }
        visit(token);
        if (comma == std::string_view::npos)
        {
            return;
        }
        value.remove_prefix(comma + 1);
    }
}

struct field_view
{
    std::string_view name, value;

    [[nodiscard]] header_field own() const
    {
        return {std::string(name), std::string(value)};
    }
};

// The first byte outside the token must be the specified delimiter.
// Check both in one pass, including whitespace before a field colon.
std::size_t token_end(std::string_view line, char delimiter)
{
    std::size_t end = 0;
    while (end < line.size() && token_char(line[end]))
    {
        ++end;
    }
    if (!end || end == line.size() || line[end] != delimiter)
    {
        throw parse_failure{400};
    }
    return end;
}

field_view parse_field(std::string_view line)
{
    const auto colon = token_end(line, ':');
    const auto name = line.substr(0, colon);
    const auto value = trim(line.substr(colon + 1));
    if (!valid_value(value))
    {
        throw parse_failure{400};
    }
    return {name, value};
}

PACE_ALWAYS_INLINE field_view read_field(std::string_view& text, std::size_t& remaining, std::size_t colon)
{
    const auto tail = text.substr(colon + 1);
    const auto length = http::field_scan::valid_prefix<false>(tail);
    if (!tail.substr(length).starts_with("\r\n"))
    {
        throw parse_failure{400};
    }
    const field_view field{text.substr(0, colon), trim(tail.substr(0, length))};
    --remaining;
    text = tail.substr(length + 2);
    return field;
}

field_view take_field(std::string_view& text, std::size_t& remaining)
{
    if (remaining == 0)
    {
        // Preserve the syntax error for an empty or unterminated line.
        const auto end = header_scan::find_crlf(text);
        throw parse_failure{end == 0 || end == std::string_view::npos ? 400U : 431U};
    }
    return read_field(text, remaining, token_end(text, ':'));
}

template <class Visit>
void visit_fields(std::string_view text, std::size_t maximum, Visit visit)
{
    while (!text.empty())
    {
        visit(take_field(text, maximum));
    }
}

} // namespace

void header_scan::parse_fields(header_map& fields, std::string_view text, std::size_t maximum)
{
    fields.reserve(std::min(maximum, static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'))));
    visit_fields(
        text,
        maximum - std::min(fields.size(), maximum),
        [&](field_view field) { fields.push_back(field.own()); }
    );
}

namespace
{
using header_scan::parse_fields;

void parse_content_length(framing& result, std::string_view value, bool representation_only)
{
    if (result.length || result.representation_length || value.empty())
    {
        throw parse_failure{400};
    }
    std::uint64_t length = 0;
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), length);
    if (error != std::errc{} || end != value.data() + value.size())
    {
        throw parse_failure{400};
    }
    if (representation_only)
    {
        result.representation_length = length;
    }
    else
    {
        if (length > SIZE_MAX)
        {
            throw parse_failure{400};
        }
        result.length = static_cast<std::size_t>(length);
    }
}

// For a single site one strict parse can cover both Host and site
// checks. A legal Host need not be a legal site. Defer all other site
// decisions until after the whole head passes HTTP validation.
bool check_host(std::string_view value, bool site)
{
    if (site && http_url::is_origin_site(value))
    {
        return true;
    }
    if (!http::multiplex_fields::valid_host_field(value))
    {
        throw parse_failure{400};
    }
    return false;
}

// Keep the request scanner and the full framing parser in agreement about
// which fields can affect message boundaries, routing or protocol switches.
enum class framing_field
{
    other,
    host,
    content_length,
    transfer_encoding,
    connection,
    trailer,
    upgrade,
    expect,
    early_data,
};

framing_field classify_field(std::string_view name) noexcept
{
    switch (name.size())
    {
        case 4:
            return iequals(name, "host") ? framing_field::host : framing_field::other;
        case 6:
            return iequals(name, "expect") ? framing_field::expect : framing_field::other;
        case 7:
            if (iequals(name, "trailer"))
            {
                return framing_field::trailer;
            }
            return iequals(name, "upgrade") ? framing_field::upgrade : framing_field::other;
        case 10:
            if (iequals(name, "connection"))
            {
                return framing_field::connection;
            }
            return iequals(name, "early-data") ? framing_field::early_data : framing_field::other;
        case 14:
            return iequals(name, "content-length") ? framing_field::content_length : framing_field::other;
        case 17:
            return iequals(name, "transfer-encoding") ? framing_field::transfer_encoding : framing_field::other;
        default:
            return framing_field::other;
    }
}

struct framing_options
{
    bool request = false;
    bool site = false;
    bool representation_only = false;
};

template <class Fields>
framing parse_framing(const Fields& fields, std::string_view version, framing_options options)
{
    framing result;
    result.keep_alive = version == "HTTP/1.1";
    bool has_transfer = false;
    bool host = false;
    bool seen_early_data = false;
    std::vector<std::string> declared_trailers;
    for (const auto& field : fields)
    {
        const auto kind = classify_field(field.name);
        const auto value = std::string_view(field.value);
        if (kind == framing_field::content_length)
        {
            parse_content_length(result, value, options.representation_only);
        }
        else if (kind == framing_field::transfer_encoding)
        {
            if (has_transfer)
            {
                throw parse_failure{400};
            }
            has_transfer = true;
            if (iequals(value, "chunked"))
            {
                result.chunked = true;
                continue;
            }
            std::size_t codings = 0;
            bool chunked = false;
            visit_tokens(
                value,
                [&](std::string_view token)
                {
                    ++codings;
                    chunked = iequals(token, "chunked");
                }
            );
            if (codings != 1 || !chunked)
            {
                // Ambiguous framing still takes precedence over unsupported coding.
                for (const auto& candidate : fields)
                {
                    if (iequals(candidate.name, "content-length"))
                    {
                        throw parse_failure{400};
                    }
                }
                throw parse_failure{501};
            }
            result.chunked = true;
        }
        else if (options.request && kind == framing_field::host)
        {
            if (host)
            {
                throw parse_failure{400};
            }
            result.site_host = check_host(value, options.site);
            host = true;
        }
        else if (kind == framing_field::connection)
        {
            if (iequals(value, "keep-alive"))
            {
                result.keep_alive_named = true;
                continue;
            }
            if (iequals(value, "close"))
            {
                result.close_named = true;
                continue;
            }
            visit_tokens(
                value,
                [&](std::string_view token)
                {
                    if (iequals(token, "content-length") || iequals(token, "transfer-encoding")
                        || iequals(token, "host") || iequals(token, "trailer"))
                    {
                        throw parse_failure{400};
                    }
                    if (iequals(token, "keep-alive"))
                    {
                        result.keep_alive_named = true;
                    }
                    else if (iequals(token, "close"))
                    {
                        result.close_named = true;
                    }
                    else
                    {
                        result.connection_fields.emplace_back(token);
                    }
                }
            );
        }
        else if (kind == framing_field::trailer)
        {
            visit_tokens(value, [&](std::string_view token) { declared_trailers.emplace_back(token); });
        }
        else if (options.request && kind == framing_field::upgrade)
        {
            result.upgrade = true;
        }
        else if (options.request && kind == framing_field::expect)
        {
            // 100-continue is the only expectation defined; an HTTP/1.0 request cannot use it and is served as usual.
            if (!iequals(value, "100-continue"))
            {
                throw parse_failure{417};
            }
            result.expect_continue = version == "HTTP/1.1";
        }
        else if (options.request && !seen_early_data && kind == framing_field::early_data)
        {
            seen_early_data = true;
            result.early_data = value == "1";
        }
    }
    if (options.request && version == "HTTP/1.1" && !host)
    {
        throw parse_failure{400};
    }
    if (has_transfer && (result.length || result.representation_length || version != "HTTP/1.1"))
    {
        throw parse_failure{400};
    }
    for (const auto& name : declared_trailers)
    {
        if (!result.chunked || forbidden_trailer(name) || result.nominates(name))
        {
            throw parse_failure{400};
        }
    }
    result.keep_alive = !result.close_named && (result.keep_alive || result.keep_alive_named);
    return result;
}

// Forwarding needs owned copies only for fields that reach the next hop. Keep
// views into the received bytes until all Connection nominations are known.
framing parse_forwarded_fields(
    response& result,
    forwarded_head& forwarded,
    std::string_view text,
    std::size_t maximum,
    bool representation_only
)
{
    std::array<field_view, 8> local;
    std::size_t count = 0;
    std::vector<field_view> overflow;
    visit_fields(
        text,
        maximum,
        [&](field_view field)
        {
            if (count < local.size())
            {
                local[count] = field;
            }
            else
            {
                if (overflow.empty())
                {
                    overflow.assign(local.begin(), local.end());
                }
                overflow.push_back(field);
            }
            ++count;
        }
    );
    const auto fields = overflow.empty() ? std::span(local).first(count) : std::span(overflow);
    auto frame = parse_framing(fields, result.version, {.representation_only = representation_only});
    forwarded.begin();
    const auto append = [&](std::string_view name, std::string_view value)
    {
        if (forwarded.edit)
        {
            result.headers.push_back({std::string(name), std::string(value)});
        }
        else
        {
            forwarded.append(name, value);
        }
    };
    bool have_type = false;
    for (const auto& field : fields)
    {
        if (http::hop_field(field.name) || frame.nominates(field.name))
        {
            continue;
        }
        if (iequals(field.name, "content-type"))
        {
            if (!have_type)
            {
                if (!field.value.empty() && result.status != 204)
                {
                    append("Content-Type", field.value);
                }
                have_type = true;
            }
        }
        else
        {
            append(field.name, field.value);
        }
    }
    return frame;
}

// A complete head may live in the connection's read window or in pending after
// a fragmented read. Keep the read-ahead in place until the parser consumes it.
struct received_head
{
    std::string_view bytes{};
    std::size_t size = 0;
    bool in_pending = false;
    // A rejected head carries no borrowed storage. Return the wire error
    // through the socket awaiter instead of unwinding the suspended reader.
    std::uint16_t error_status = 0;

    [[nodiscard]] std::string_view fields() const noexcept
    {
        return bytes.substr(0, size - 2);
    }

    void consume(std::string& pending, std::size_t body_size = 0) const
    {
        if (in_pending)
        {
            pending.erase(0, size + body_size);
        }
        else
        {
            pending.assign(bytes.substr(size + body_size));
        }
    }
};

constexpr std::size_t head_window = 8192;
constexpr std::size_t compact_head_window = 1024;
// A posted receive owns its window while idle. Leave room for a changing
// path and small extra fields, and for the reply between successive reads.
constexpr std::size_t short_head_window = 160;
constexpr std::size_t idle_head_window = 256 - 16;
constexpr std::size_t request_head_window = 512 - 16;
// Fit a 4 KiB body plus common headers, leaving space for string capacity rounding.
// Large fixed-length responses switch to a separate DATA window after the head.
constexpr std::size_t gateway_head_window = 5120 - 16;

// A readiness wait needs no receive buffer. Completion backends own their posted
// receive until it completes, and grow the window only for a fragmented head.
struct request_window
{
    static inline thread_local std::unique_ptr<std::byte[]> spare;
    std::unique_ptr<std::byte[]> bytes;
    std::uint32_t capacity = 0;
    // A protocol probe can supply the first 240 bytes. Leave enough room
    // for the rest of a typical request before choosing a steady window.
    static constexpr unsigned initial = 1024 - 16;
    static constexpr unsigned burst = 2048 - 16;
    std::uint16_t preferred = initial;
    // An isolated large head must not leave a 16 KiB receive on an idle socket.
    static constexpr unsigned wide = 2 * head_window;
    static_assert(wide <= std::numeric_limits<std::uint16_t>::max());
    std::uint8_t short_heads = 0;
    bool previous_large = false;

    static unsigned bucket(std::size_t size)
    {
        if (size <= request_head_window)
        {
            return request_head_window;
        }
        if (size <= initial)
        {
            return initial;
        }
        if (size <= burst)
        {
            return burst;
        }
        return size <= gateway_head_window ? gateway_head_window : head_window;
    }

    // An idle connection only needs its next receive. Keep one empty
    // assembly buffer per worker for split heads, including large cookies.
    static inline thread_local std::string assembly;

    static void release_empty(std::string& pending)
    {
        if (pending.empty() && pending.capacity() > std::string{}.capacity())
        {
            if (pending.capacity() <= 2 * head_window && pending.capacity() > assembly.capacity())
            {
                pending.swap(assembly);
            }
            std::string{}.swap(pending);
        }
    }

    static void save_fragment(std::string& pending, std::string_view input)
    {
        if (input.size() > pending.capacity() && assembly.capacity() >= input.size())
        {
            pending.swap(assembly);
        }
        pending.assign(input);
    }

    static std::size_t received_size(const socket_io_result& result)
    {
        if (result.error)
        {
            throw std::system_error(result.error.code(), "TCP read_some");
        }
        return static_cast<std::size_t>(result.value);
    }

    std::span<std::byte> receive_buffer(std::size_t pending, std::size_t wanted)
    {
        const auto size = std::min(pending < preferred ? preferred : head_window, wanted);
        if (capacity < size)
        {
            bytes = std::make_unique_for_overwrite<std::byte[]>(size);
            capacity = static_cast<std::uint32_t>(size);
        }
        return {bytes.get(), size};
    }

    // Keep the storage descriptor used only by try_read out of the idle coroutine frame.
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::noinline]]
#elif defined(_MSC_VER)
    __declspec(noinline)
#endif
    std::optional<std::size_t> read_ready(tcp::stream& stream, std::size_t max_bytes)
    {
        const auto limit = preferred == wide ? wide : head_window;
        tcp::read_hint::storage scratch{std::min(limit, max_bytes), spare, bytes, wide};
        return tcp::read_hint::try_read(stream, scratch);
    }

    // Repeatedly filling the smallest posted receive with a pipeline would
    // split short bodies and force a flush every few requests. Grow only
    // after several replies shared a batch. Isolated requests still shrink
    // the window using the normal short-head rule.
    void pipelined()
    {
        if (capacity && preferred <= burst)
        {
            preferred = burst;
            short_heads = 0;
        }
    }

    void consumed(const received_head& head, bool first, bool has_body)
    {
        const bool large = head.size > head_window;
        const bool repeated = large && previous_large;
        previous_large = large;
        if (capacity || (first && head.in_pending) || large || preferred == wide)
        {
            // Only consecutive large heads qualify for the widest receive. Do
            // not count body or pipelined bytes, and shrink on the first small
            // head. Keep smaller buckets across occasional short requests.
            // bytes includes the unread suffix, before any body consumption.
            const bool compact = !has_body && head.bytes.size() == head.size && head.size <= idle_head_window - 48;
            const auto idle = head.size <= short_head_window - 48 ? short_head_window : idle_head_window;
            const auto needed = repeated ? wide : compact ? idle : bucket(head.bytes.size());
            if (first || preferred == wide || needed >= preferred || ++short_heads == 8)
            {
                preferred = static_cast<std::uint16_t>(needed);
                short_heads = 0;
            }
        }
    }

    // The rest of the last receive can still be feeding a pipeline while
    // consumed() updates the size to use for the next receive.
    void release_consumed()
    {
        if (!capacity && bytes)
        {
            spare = std::move(bytes);
        }
        else if (capacity > preferred)
        {
            bytes.reset();
            capacity = 0;
        }
    }
};

// The session owns the TCP window. A TLS plaintext view lasts until
// the next read. In both cases compact() saves any unread suffix before
// reading again or handing the transport to a streaming route.
// Applications always receive their own fields and body.
struct request_input
{
    std::string& storage;
    request_window* window = nullptr;
    std::string_view borrowed{};
    std::size_t offset = 0;

    std::string_view remaining() const
    {
        return (borrowed.empty() ? std::string_view(storage) : borrowed).substr(offset);
    }

    void consume(const received_head& head)
    {
        if (head.in_pending)
        {
            offset += head.size;
        }
        else
        {
            borrowed = head.bytes.substr(head.size);
        }
    }

    void compact()
    {
        if (!borrowed.empty())
        {
            if (const auto rest = remaining(); !rest.empty())
            {
                request_window::save_fragment(storage, rest);
            }
            borrowed = {};
            offset = 0;
        }
        else if (offset)
        {
            storage.erase(0, std::exchange(offset, 0));
        }
        if (window)
        {
            window->release_consumed();
        }
    }
};

template <bool posted = false, class Transport, class Window>
task<std::optional<received_head>> read_head(
    Transport& stream,
    std::string& pending,
    Window& window,
    std::size_t max_header_bytes,
    bool* head_request = nullptr,
    bool* response_started = nullptr,
    std::size_t initial_window = head_window
)
{
    if constexpr (std::is_same_v<Window, request_window>)
    {
        // A body reader can also have consumed the last of the read-ahead.
        request_window::release_empty(pending);
        if (window.preferred == request_window::wide)
        {
            initial_window = request_window::wide;
        }
    }
    std::string_view input = pending;
    bool in_pending = true;
    std::size_t search = 0;
    for (;;)
    {
        if (head_request)
        {
            *head_request = input.starts_with("HEAD ");
        }
        if (response_started && !input.empty())
        {
            *response_started = true;
        }
        const auto end = header_scan::find_fields_end(input, search);
        if (end != std::string_view::npos && end + 4 <= max_header_bytes)
        {
            co_return received_head{input, end + 4, in_pending};
        }
        if (input.size() >= max_header_bytes)
        {
            co_return received_head{.error_status = 431};
        }
        if (!in_pending)
        {
            if constexpr (std::is_same_v<Window, request_window>)
            {
                request_window::save_fragment(pending, input);
            }
            else
            {
                pending.assign(input);
            }
        }
        search = pending.size() > 3 ? pending.size() - 3 : 0;
        const auto wanted = std::min(pending.empty() ? initial_window : head_window, max_header_bytes - pending.size());
        if constexpr (std::is_same_v<Window, request_window>)
        {
            std::size_t count;
            if constexpr (posted)
            {
                const auto buffer = window.receive_buffer(pending.size(), wanted);
                const auto result = co_await tcp::read_hint::post(stream, buffer);
                if (!result.supported)
                {
                    count = co_await tcp::read_hint::retry(stream, buffer);
                }
                else
                {
                    count = request_window::received_size(result);
                }
            }
            else
            {
                // A readiness wait returns the allocation to the worker. Its
                // spare can be reused for either receive size.
                tcp::read_hint::storage scratch{wanted, request_window::spare, window.bytes, request_window::wide};
                count = co_await tcp::read_hint::read(stream, scratch);
            }
            input = {reinterpret_cast<const char*>(window.bytes.get()), count};
        }
        else if constexpr (requires(Transport& input) { input.read_view(std::size_t{}); })
        {
            input = as_string_view(co_await stream.read_view(wanted));
        }
        else
        {
            if (window.size() < wanted)
            {
                window.resize(wanted);
            }
            const auto count = co_await stream.read_some(pace::as_writable_bytes(std::span(window.data(), wanted)));
            input = std::string_view(window).substr(0, count);
        }
        if (input.empty())
        {
            if (pending.empty())
            {
                co_return std::nullopt;
            }
            co_return received_head{.error_status = 400};
        }
        in_pending = !pending.empty();
        if (in_pending)
        {
            pending.append(input);
            input = pending;
        }
    }
}

template <class Transport>
task<void> fill_chunk_terminator(Transport& stream, std::string& pending)
{
    std::array<char, 2> buffer{};
    while (pending.size() < buffer.size())
    {
        const auto wanted = buffer.size() - pending.size();
        const auto count = co_await stream.read_some(pace::as_writable_bytes(std::span<char>(buffer.data(), wanted)));
        if (!count)
        {
            throw parse_failure{400};
        }
        pending.append(buffer.data(), count);
    }
}

template <class Transport>
task<std::string> read_line(Transport& stream, std::string& pending, std::size_t maximum)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): scratch buffer; only bytes read are consumed
    std::array<char, 1024> buffer;
    for (;;)
    {
        const auto end = header_scan::find_crlf(pending);
        if (end != std::string::npos)
        {
            if (end + 2 > maximum)
            {
                throw parse_failure{431};
            }
            auto line = pending.substr(0, end);
            pending.erase(0, end + 2);
            co_return line;
        }
        if (pending.size() >= maximum)
        {
            throw parse_failure{431};
        }
        const auto count = co_await stream.read_some(
            pace::as_writable_bytes(std::span<char>(buffer.data(), std::min(buffer.size(), maximum - pending.size())))
        );
        if (!count)
        {
            throw parse_failure{400};
        }
        pending.append(buffer.data(), count);
    }
}

std::size_t chunk_size(std::string_view line)
{
    const auto semicolon = line.find(';');
    auto digits = line.substr(0, semicolon);
    if (semicolon != std::string_view::npos)
    {
        while (!digits.empty() && (digits.back() == ' ' || digits.back() == '\t'))
        {
            digits.remove_suffix(1);
        }
    }
    // Strict hexadecimal: no sign, prefix, whitespace or empty number.
    if (digits.empty()
        || !std::all_of(
            digits.begin(),
            digits.end(),
            [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
        ))
    {
        throw parse_failure{400};
    }
    std::size_t size = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), size, 16);
    if (error != std::errc{} || end != digits.data() + digits.size())
    {
        throw parse_failure{400};
    }
    if (semicolon == std::string_view::npos)
    {
        return size;
    }
    line.remove_prefix(semicolon);
    // Extensions are syntactically checked and ignored; line bytes are bounded.
    while (!line.empty())
    {
        if (line.front() != ';')
        {
            throw parse_failure{400};
        }
        line.remove_prefix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        {
            line.remove_prefix(1);
        }
        std::size_t length = 0;
        while (length < line.size() && token_char(static_cast<unsigned char>(line[length])))
        {
            ++length;
        }
        if (length == 0)
        {
            throw parse_failure{400};
        }
        line.remove_prefix(length);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        {
            line.remove_prefix(1);
        }
        if (!line.empty() && line.front() == '=')
        {
            line.remove_prefix(1);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            {
                line.remove_prefix(1);
            }
            if (line.empty())
            {
                throw parse_failure{400};
            }
            if (line.front() == '"')
            {
                line.remove_prefix(1);
                bool ended = false;
                while (!line.empty())
                {
                    auto c = static_cast<unsigned char>(line.front());
                    line.remove_prefix(1);
                    if (c == '"')
                    {
                        ended = true;
                        break;
                    }
                    if (c == '\\')
                    {
                        if (line.empty())
                        {
                            throw parse_failure{400};
                        }
                        c = static_cast<unsigned char>(line.front());
                        line.remove_prefix(1);
                    }
                    if (c != '\t' && (c < 0x20 || c == 0x7f))
                    {
                        throw parse_failure{400};
                    }
                }
                if (!ended)
                {
                    throw parse_failure{400};
                }
            }
            else
            {
                length = 0;
                while (length < line.size() && token_char(static_cast<unsigned char>(line[length])))
                {
                    ++length;
                }
                if (length == 0)
                {
                    throw parse_failure{400};
                }
                line.remove_prefix(length);
            }
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            {
                line.remove_prefix(1);
            }
        }
    }
    return size;
}

// A small chunked upload can be complete in the same read as its head. Borrow
// only whole chunks until the terminal CRLF is present. Incomplete input,
// trailers and long sequences are left untouched for read_body().
bool consume_buffered_chunks(request_input& pending, const limits& bounds, std::size_t limit, std::string& body)
{
    const auto available = pending.remaining();
    auto input = available;
    std::array<std::string_view, 8> parts;
    std::size_t total = 0;
    for (std::size_t count = 0; count < bounds.max_chunks; ++count)
    {
        std::size_t size = 0;
        const auto line = input.substr(0, bounds.max_chunk_line_bytes);
        if (line.empty())
        {
            return false;
        }
        // Unsigned from_chars accepts a run of hexadecimal digits with no sign,
        // base prefix or whitespace. Consume it only with the complete CRLF.
        const auto [end, error] = std::from_chars(line.data(), line.data() + line.size(), size, 16);
        const auto digits = static_cast<std::size_t>(end - line.data());
        if (error == std::errc{} && line.substr(digits).starts_with("\r\n"))
        {
            input.remove_prefix(digits + 2);
        }
        else
        {
            // Keep extensions and malformed sizes on the full grammar.
            const auto boundary = header_scan::find_crlf(line);
            if (boundary == std::string_view::npos)
            {
                return false;
            }
            size = chunk_size(line.substr(0, boundary));
            input.remove_prefix(boundary + 2);
        }
        if (!size)
        {
            // The blank line is part of the trailer byte budget, even with no fields.
            if (bounds.max_trailer_bytes < 2 || !input.starts_with("\r\n"))
            {
                return false;
            }
            if (count == 1)
            {
                body.append(parts.front());
            }
            else if (count)
            {
                body.reserve(total);
                for (const auto part : std::span(parts).first(count))
                {
                    body.append(part);
                }
            }
            pending.offset += available.size() - input.size() + 2;
            return true;
        }
        if (count == parts.size() || size > limit - total || size > input.size()
            || !input.substr(size).starts_with("\r\n"))
        {
            return false;
        }
        parts[count] = input.substr(0, size);
        total += size;
        input.remove_prefix(size + 2);
    }
    return false;
}

// Consume an already buffered fixed-length body without constructing a lazy
// reader task. Keep surplus bytes for the next pipelined message.
bool consume_buffered_body(request_input& pending, std::size_t length, std::size_t limit, std::string& body)
{
    if (length > limit)
    {
        throw parse_failure{413};
    }
    if (length)
    {
        const auto available = pending.remaining();
        if (available.size() < length)
        {
            return false;
        }
        http::response_body_buffer::acquire(body, length);
        body.assign(available.substr(0, length));
        pending.offset += length;
    }
    return true;
}

template <class Transport>
task<void> read_trailers(
    Transport& stream,
    std::string& pending,
    const framing& frame,
    limits bounds,
    header_map& trailers
)
{
    std::size_t trailer_bytes = 0;
    for (;;)
    {
        auto line = co_await read_line(stream, pending, bounds.max_trailer_bytes - trailer_bytes);
        trailer_bytes += line.size() + 2;
        if (line.empty())
        {
            break;
        }
        if (trailers.size() >= bounds.max_trailer_fields)
        {
            throw parse_failure{431};
        }
        auto field = parse_field(line);
        if (forbidden_trailer(field.name) || frame.nominates(field.name))
        {
            throw parse_failure{400};
        }
        trailers.push_back(field.own());
    }
}

template <class Transport>
task<void> read_fixed_body(
    Transport& stream,
    received_head head,
    std::string& pending,
    std::size_t length,
    std::string& body,
    std::size_t prefix = 0
);

template <class Transport>
task<void> read_body(
    Transport& stream,
    std::string& pending,
    const framing& frame,
    const limits& bounds,
    std::size_t limit,
    std::string& body,
    header_map& trailers
)
{
    if (!frame.chunked)
    {
        const auto length = frame.length.value_or(0);
        if (length > limit)
        {
            throw parse_failure{413};
        }
        if (pending.size() < length)
        {
            co_await read_fixed_body(stream, {pending, 0, true}, pending, length, body);
            co_return;
        }
        body.assign(pending.data(), length);
        pending.erase(0, length);
        co_return;
    }
    for (std::size_t chunks = 0;; ++chunks)
    {
        if (chunks >= bounds.max_chunks)
        {
            throw parse_failure{413};
        }
        const auto line = co_await read_line(stream, pending, bounds.max_chunk_line_bytes);
        const auto size = chunk_size(line);
        if (size > limit - body.size())
        {
            throw parse_failure{413};
        }
        if (!size)
        {
            break;
        }
        // Read data and terminator independently to avoid size+2 overflow.
        if (size > pending.size())
        {
            co_await read_fixed_body(stream, {pending, 0, true}, pending, body.size() + size, body, body.size());
        }
        else
        {
            body.append(pending.data(), size);
            pending.erase(0, size);
        }
        if (pending.size() < 2)
        {
            co_await fill_chunk_terminator(stream, pending);
        }
        if (!pending.starts_with("\r\n"))
        {
            throw parse_failure{400};
        }
        pending.erase(0, 2);
    }
    co_await read_trailers(stream, pending, frame, bounds, trailers);
}

// One bounded spare per worker, never one per keep-alive connection. Take
// ownership before parsing so an exception or suspended handler cannot leave
// a partially filled request in the spare.
struct request_head_storage
{
    std::string target;
    std::vector<header_field> fields;
};

request_head_storage& head_storage()
{
    thread_local request_head_storage storage;
    return storage;
}

void recycle_request_fields(header_map& headers, std::vector<header_field>& spare)
{
    if constexpr (!http::detail::cache_request_fields)
    {
        // Preserve capacity, never any usable parsed values.
        for (auto& field : headers)
        {
            field.name.clear();
            field.value.clear();
        }
    }
    http::detail::header_storage::recycle(headers, spare);
}

void recycle_request_head(request& message)
{
    if (message.headers.size() <= 1 && message.target.capacity() <= std::string{}.capacity())
    {
        return;
    }
    auto& spare = head_storage();
    if (message.target.capacity() > spare.target.capacity() && message.target.capacity() <= 4096)
    {
        spare.target.swap(message.target);
        if constexpr (!http::detail::cache_request_fields)
        {
            spare.target.clear();
        }
    }
    if (message.headers.size() > 1)
    {
        recycle_request_fields(message.headers, spare.fields);
    }
}

// Keep offsets into a private copy of validated wire bytes. The read window
// moves as requests are consumed, and a handler may move the entire request.
// Only a coalesced batch can also remember request lines and routes.
struct batch_fields
{
    batch_fields() = default;
    ~batch_fields() = default;
    batch_fields(const batch_fields&) = delete;
    batch_fields& operator=(const batch_fields&) = delete;
    batch_fields(batch_fields&&) = delete;
    batch_fields& operator=(batch_fields&&) = delete;

    // Offsets are relative to the copied field section. A short run of
    // headers need not retain two string_views per field in every batch.
    struct location
    {
        std::uint16_t name, name_size, value, value_size;
    };

    struct snapshot
    {
        std::string_view head, wire;
        unsigned offset{}, count{};
        std::uint16_t method_size{}, target_size{};
        framing frame;
        http::detail::handler_base::route_hint route;
    };

    // Bound the total bytes and descriptors even if every request differs.
    std::array<char, 320> storage{};
    std::array<location, 16> fields{};
    std::array<snapshot, 4> images{};
    unsigned used{}, written{}, end{};
    // A one-based index distinguishes two different validated heads in the same batch.
    unsigned repeated{};

    void clear() noexcept
    {
        // Forget borrowed routes before lending the batch to another connection.
        for (auto& image : std::span(images).first(used))
        {
            image.route = {};
        }
        used = written = end = 0;
        repeated = 0;
    }

    batch_fields* cache() noexcept
    {
        return this;
    }

    http::detail::handler_base::route_hint* route(unsigned image) noexcept
    {
        return image ? &images[image - 1].route : nullptr;
    }

    bool prepare_next(unsigned image, request&) const noexcept
    {
        return image && repeated;
    }

    // On the next loop iteration the cursor still points at this exact
    // head. Include the terminating empty line in the comparison so an
    // extra field or a partial terminator always goes through the scanner.
    std::size_t match_next(std::string_view input) noexcept
    {
        for (unsigned i = 0; i < used; ++i)
        {
            const auto head = images[i].head;
            if (!head.empty() && input.size() >= head.size() + 2 && input.starts_with(head)
                && input.substr(head.size(), 2) == "\r\n")
            {
                repeated = i + 1;
                return head.size() + 2;
            }
        }
        repeated = 0;
        return 0;
    }

    const snapshot* find_fields(std::string_view input) const noexcept
    {
        for (unsigned i = 0; i < used; ++i)
        {
            if (images[i].wire == input)
            {
                return &images[i];
            }
        }
        return nullptr;
    }

    bool begin(std::string_view head, std::string_view& section, const request& message)
    {
        const auto room = storage.size() - written;
        if (used == images.size() || end == fields.size() || section.size() > room)
        {
            return false;
        }
        // Only an origin-form line can be reused without URI conversion.
        const bool whole = head.size() <= room && message.target.starts_with('/');
        const auto input = whole ? head : section;
        auto* dest = storage.data() + written;
        std::copy(input.begin(), input.end(), dest);
        auto& image = images[used];
        image.head = whole ? std::string_view(dest, head.size()) : std::string_view{};
        image.wire = {dest + (input.size() - section.size()), section.size()};
        image.method_size = whole ? static_cast<std::uint16_t>(message.method.size()) : 0;
        image.target_size = whole ? static_cast<std::uint16_t>(message.target.size()) : 0;
        section = image.wire;
        return true;
    }

    // Different origin-form lines may share one validated field section.
    // Keep the earlier full head and share its existing field offsets.
    void remember_line(const snapshot& source, std::string_view head, std::string_view section, const request& message)
    {
        if (head.size() <= storage.size() - written && message.target.starts_with('/') && begin(head, section, message))
        {
            auto& image = images[used++];
            image.frame = source.frame;
            image.offset = source.offset;
            image.count = source.count;
            written += static_cast<unsigned>(head.size());
        }
    }

    void commit(const framing& frame, std::size_t count)
    {
        if (count > fields.size() - end || !frame.connection_fields.empty())
        {
            return;
        }
        auto& image = images[used++];
        image.frame = frame;
        image.offset = end;
        image.count = static_cast<unsigned>(count);
        end += image.count;
        written += static_cast<unsigned>(image.head.empty() ? image.wire.size() : image.head.size());
    }

    // Between requests, keep only validated HTTP/1.1 framing fields.
    // Never keep a request line, route or application field in this cache.
    void save_section(
        std::string_view section,
        const header_map& headers,
        const framing& frame,
        std::span<const location> offsets
    )
    {
        if (headers.size() > offsets.size() || !frame.connection_fields.empty() || section.size() > storage.size())
        {
            return;
        }
        for (const auto& field : headers)
        {
            const std::string_view name = field.name;
            if (!iequals(name, "host") && !iequals(name, "content-length") && !iequals(name, "transfer-encoding")
                && !iequals(name, "connection"))
            {
                return;
            }
        }
        if (used == images.size() || headers.size() > fields.size() - end || section.size() > storage.size() - written)
        {
            clear();
        }
        auto* dest = storage.data() + written;
        std::copy(section.begin(), section.end(), dest);
        images[used].wire = {dest, section.size()};
        std::copy_n(offsets.begin(), headers.size(), fields.data() + end);
        commit(frame, headers.size());
    }

    field_view at(const snapshot& item, std::size_t index) const
    {
        const auto& entry = fields[item.offset + index];
        return {item.wire.substr(entry.name, entry.name_size), item.wire.substr(entry.value, entry.value_size)};
    }
};

// Without a wire cache the only hint belongs to the immutable routing
// table. Match its method and path against every freshly parsed request.
struct direct_routes
{
    direct_routes() = default;
    ~direct_routes() = default;
    direct_routes(const direct_routes&) = delete;
    direct_routes& operator=(const direct_routes&) = delete;
    direct_routes(direct_routes&&) = delete;
    direct_routes& operator=(direct_routes&&) = delete;

    http::detail::handler_base::route_key key;
    http::detail::handler_base::route_hint hint{.exact = &key};

    void reset() noexcept
    {
        key = {};
        hint = {.exact = &key};
    }

    batch_fields* cache() noexcept
    {
        return nullptr;
    }

    bool prepare_next(unsigned, request& message) const
    {
        // A non-origin form can leave a derived authority or scheme.
        if (message.form != http::target_form::origin)
        {
            return false;
        }
        // The parser replaces the line and every field before dispatch.
        // A bodyless request might never write a body.
        message.body.clear();
        // The next complete head is already in the same receive. Keep
        // bounded slots private until overwritten or destroyed.
        const auto* fields = http::detail::header_storage::descriptors(message.headers);
        // 16 descriptors plus their strings fit within the worker's
        // spare budget, without another walk to total capacities.
        if (!fields || fields->capacity() <= 16)
        {
            bool bounded = true;
            for (const auto& field : message.headers)
            {
                if (field.never_index || field.name.capacity() > 128 || field.value.capacity() > 512)
                {
                    bounded = false;
                    break;
                }
            }
            if (bounded)
            {
                return true;
            }
        }
        if (fields)
        {
            recycle_request_fields(message.headers, head_storage().fields);
        }
        message.headers.clear();
        return true;
    }

    http::detail::handler_base::route_hint* route(unsigned) noexcept
    {
        return &hint;
    }
};

// A second exact key is owned only by the current contiguous batch.
struct pipeline_routes : direct_routes
{
    http::detail::handler_base::route_key earlier;
    const http::detail::handler_base* alternate = nullptr;
    const http::detail::handler_base* table = nullptr;

    void clear() noexcept
    {
        direct_routes::reset();
        alternate = nullptr;
        table = nullptr;
        earlier = {};
    }

    const http::detail::handler_base* select(const request& message)
    {
        if (hint.exact->matches(message))
        {
            return hint.direct;
        }
        if (alternate && table == hint.router && earlier.matches(message))
        {
            return alternate;
        }
        alternate = hint.direct;
        table = hint.router;
        earlier = *hint.exact;
        return nullptr;
    }
};

// A single-entry hint for requests outside a pipeline. The worker keeps
// neither a request nor a handler alive. Both borrowed strings come from
// the immutable table, and resolve rechecks the current method and path.
struct recent_route
{
    using base = http::detail::handler_base;
    direct_routes routes;
    std::weak_ptr<const base> owner;

    static recent_route& local()
    {
        static thread_local recent_route last;
        return last;
    }

    // After the first reply has opened a batch, import the worker hint
    // only if it still names the same live immutable routing table.
    static void start(direct_routes& first, const base* root)
    {
        const auto& last = local();
        if (root && last.routes.hint.router == root && !last.owner.expired())
        {
            first.key = last.routes.key;
            first.hint = {.router = root, .direct = last.routes.hint.direct, .exact = &first.key};
        }
    }

    static const base* resolve(
        const handler& target,
        request& message,
        std::optional<response>& immediate,
        base::route_hint* batch
    )
    {
        if (batch)
        {
            return http::detail::handler_access::resolve(target, message, immediate, batch);
        }

        auto& last = local();
        if (last.routes.hint.router && last.owner.expired())
        {
            // The next table could occupy the same address.
            last.routes.reset();
        }
        const auto* previous = last.routes.hint.router;
        const auto* chosen = http::detail::handler_access::resolve(target, message, immediate, &last.routes.hint);
        if (last.routes.hint.router && last.routes.hint.router != previous)
        {
            last.owner = last.routes.hint.router->weak_from_this();
        }
        return chosen;
    }
};

// All input views belong to the wire or to an independent validated
// section. Equal lengths allow a direct overwrite of the owned bytes.
PACE_ALWAYS_INLINE void assign_input(std::string& slot, std::string_view input)
{
    if (slot.size() == input.size())
    {
        std::ranges::copy(input, slot.data());
    }
    else
    {
        slot.assign(input);
    }
}

void assign_field(header_field& slot, const field_view& field)
{
    assign_input(slot.name, field.name);
    assign_input(slot.value, field.value);
    slot.never_index = false;
}

PACE_ALWAYS_INLINE void copy_field(std::vector<header_field>& fields, std::size_t index, const field_view& field)
{
    assign_field(index < fields.size() ? fields[index] : fields.emplace_back(), field);
}

void restore_fields(header_map& headers, const batch_fields& previous, const batch_fields::snapshot& item)
{
    if (headers.size() == item.count)
    {
        for (std::size_t i = 0; i < item.count; ++i)
        {
            assign_field(headers[i], previous.at(item, i));
        }
        return;
    }
    if (!headers.empty())
    {
        if (headers.size() > 1)
        {
            http::detail::header_storage::recycle(headers, head_storage().fields);
        }
        headers.clear();
    }
    if (item.count == 1)
    {
        const auto field = previous.at(item, 0);
        http::detail::header_storage::append(headers, field.name, field.value);
        return;
    }
    auto fields = std::move(head_storage().fields);
    fields.reserve(item.count);
    for (std::size_t i = 0; i < item.count; ++i)
    {
        copy_field(fields, i, previous.at(item, i));
    }
    fields.resize(item.count);
    http::detail::header_storage::take(headers, fields);
}

// Classify while scanning the field name. Ordinary extension fields are
// still checked and copied, but do not require another framing pass.
// Defer semantic errors until the entire section passes syntax and limits.
struct request_framing_scan
{
    std::string_view host;
    std::string_view length;
    bool chunked = false;
    bool keep_alive_named = false;
    bool fallback = false;

    PACE_ALWAYS_INLINE field_view observe(framing_field kind, const field_view& field)
    {
        switch (kind)
        {
            case framing_field::other:
                break;
            case framing_field::host:
                fallback = !host.empty() || field.value.empty();
                host = field.value;
                break;
            case framing_field::content_length:
                fallback = !length.empty() || field.value.empty() || chunked;
                length = field.value;
                break;
            case framing_field::transfer_encoding:
                fallback = !length.empty() || field.value != "chunked" || chunked;
                chunked = true;
                break;
            case framing_field::connection:
                keep_alive_named = iequals(field.value, "keep-alive");
                fallback = !keep_alive_named;
                break;
            default:
                fallback = true;
                break;
        }
        return field;
    }

    PACE_ALWAYS_INLINE field_view next(std::string_view& text, std::size_t& remaining)
    {
        if (!text.empty() && remaining)
        {
            const auto first = ascii::to_lower(text.front());
            if (first == 'h' && (text.starts_with("Host:") || text.starts_with("host:")))
            {
                return observe(framing_field::host, read_field(text, remaining, 4));
            }
            if (first == 'c' && (text.starts_with("Content-Length:") || text.starts_with("content-length:")))
            {
                return observe(framing_field::content_length, read_field(text, remaining, 14));
            }
            if (first == 't' && (text.starts_with("Transfer-Encoding:") || text.starts_with("transfer-encoding:")))
            {
                return observe(framing_field::transfer_encoding, read_field(text, remaining, 17));
            }
        }
        const auto field = take_field(text, remaining);
        return observe(classify_field(field.name), field);
    }

    void finish(framing& result, const header_map& fields, bool current, bool site) const
    {
        if (fallback || !current || host.empty())
        {
            result = parse_framing(fields, current ? "HTTP/1.1" : "HTTP/1.0", {.request = true, .site = site});
            return;
        }
        result = framing{
            .chunked = chunked,
            .keep_alive = true,
            .keep_alive_named = keep_alive_named,
            .site_host = check_host(host, site),
        };
        if (!length.empty())
        {
            parse_content_length(result, length, false);
        }
    }
};

void parse_request_fields(
    framing& result,
    header_map& headers,
    bool current,
    std::string_view text,
    std::size_t following,
    std::size_t maximum,
    std::span<batch_fields::location> offsets,
    bool site
)
{
    if (text.size() == following)
    {
        headers.clear();
        result = parse_framing(headers, current ? "HTTP/1.1" : "HTTP/1.0", {.request = true, .site = site});
        return;
    }
    const auto remember = [base = text.data(), offsets](std::size_t index, const field_view& field)
    {
        if (index < offsets.size())
        {
            offsets[index] = {
                static_cast<std::uint16_t>(field.name.data() - base),
                static_cast<std::uint16_t>(field.name.size()),
                static_cast<std::uint16_t>(field.value.data() - base),
                static_cast<std::uint16_t>(field.value.size())
            };
        }
    };
    // Let the value scanner use a full vector even for a short single
    // field when more bytes are in this receive. Its terminating CRLF
    // must still fall inside the delimited field section.
    request_framing_scan section;
    auto field = section.next(text, maximum);
    if (text.size() < following)
    {
        throw parse_failure{400};
    }
    if (text.size() == following)
    {
        remember(0, field);
        if (!http::detail::cache_request_fields && headers.size() > 1)
        {
            recycle_request_fields(headers, head_storage().fields);
            headers.clear();
        }
        if (!http::detail::cache_request_fields && !headers.empty())
        {
            assign_field(headers.front(), field);
        }
        else
        {
            http::detail::header_storage::append(headers, field.name, field.value);
        }
        // With just a Host there are no framing fields. The normal field
        // scanner has already checked syntax, whitespace and count limits.
        if (!section.host.empty())
        {
            result = framing{.keep_alive = current, .site_host = check_host(field.value, site)};
            return;
        }
        result = parse_framing(headers, current ? "HTTP/1.1" : "HTTP/1.0", {.request = true, .site = site});
        return;
    }
    // A failing parse must leave no partially filled fields in the
    // worker spare. The request owns all slots before the first write.
    auto* reused = http::detail::cache_request_fields ? nullptr : http::detail::header_storage::descriptors(headers);
    auto& fields = reused ? *reused : http::detail::header_storage::take(headers, head_storage().fields);
    if (fields.empty())
    {
        const auto rest = text.substr(0, text.size() - following);
        fields.reserve(1 + std::min(maximum, static_cast<std::size_t>(std::count(rest.begin(), rest.end(), '\n'))));
    }
    std::size_t count = 0;
    // Populate the request in wire order as each field is recognized.
    // The general grammar and count-limit check only see this head.
    for (;;)
    {
        remember(count, field);
        copy_field(fields, count++, field);
        if (text.size() == following)
        {
            break;
        }
        if (section.fallback || !maximum)
        {
            text.remove_suffix(following);
            following = 0;
            field = take_field(text, maximum);
            continue;
        }
        field = section.next(text, maximum);
        if (text.size() < following)
        {
            throw parse_failure{400};
        }
    }
    fields.resize(count);
    section.finish(result, headers, current, site);
}

struct parsed_request
{
    request message;
    framing frame;
    std::uint16_t authority_default_port = 0;
};

void assign_target(request& result, std::string_view target)
{
    if (target.size() > result.target.capacity() && target.size() <= 4096)
    {
        result.target.clear();
        result.target.swap(head_storage().target);
    }
    assign_input(result.target, target);
}

bool parse_request_head(
    const received_head& received,
    parsed_request& incoming,
    request_input& pending,
    const limits& bounds,
    batch_fields* previous,
    unsigned retained,
    bool site
)
{
    const auto head = received.fields();
    if constexpr (!http::detail::cache_request_fields)
    {
        previous = nullptr;
    }
    // Only a validated origin-form HTTP/1.1 head can repeat in full. The
    // original wire bytes live in this batch, independent of the handler.
    const auto repeated = previous ? std::exchange(previous->repeated, 0U) : 0U;
    if (repeated)
    {
        auto& message = incoming.message;
        if (retained)
        {
            message.body.clear();
        }
        if (retained != repeated)
        {
            const auto& hit = previous->images[repeated - 1];
            message.method = head.substr(0, hit.method_size);
            assign_target(message, head.substr(hit.method_size + 1, hit.target_size));
            message.version = "HTTP/1.1";
            // Two request lines can share a validated field section. A different
            // section must replace every field and framing flag.
            if (!retained || previous->images[retained - 1].offset != hit.offset)
            {
                restore_fields(message.headers, *previous, hit);
                incoming.frame = hit.frame;
                message.keep_alive = incoming.frame.keep_alive;
                message.chunked = incoming.frame.chunked;
            }
        }
        pending.consume(received);
        return true;
    }
    // Including the SP verifies the whole token before a fixed-size copy.
    // Extension methods still accept the full token grammar.
    auto& result = incoming.message;
    std::size_t space{};
    bool connect = false;
    if (head.starts_with("GET ") || head.starts_with("PUT "))
    {
        space = 3;
        assign_input(result.method, head.substr(0, space));
    }
    else if (head.starts_with("POST ") || head.starts_with("HEAD "))
    {
        space = 4;
        assign_input(result.method, head.substr(0, space));
    }
    else
    {
        space = token_end(head, ' ');
        const auto method = head.substr(0, space);
        connect = method == "CONNECT";
        assign_input(result.method, method);
    }
    // A well-formed target stops at SP. Validate the version and its
    // CRLF there, without scanning the target again for a line break.
    const auto tail = head.substr(space + 1);
    const auto length = http::field_scan::valid_prefix<true>(tail);
    if (length == 0 || length == tail.size() || tail[length] != ' ')
    {
        throw parse_failure{400};
    }
    const auto target = tail.substr(0, length);
    const auto version = tail.substr(length + 1);
    constexpr std::string_view suffix = "HTTP/1.1\r\n";
    const bool current = version.starts_with(suffix);
    if (!current && !version.starts_with("HTTP/1.0\r\n"))
    {
        // Extra SP inside the request line is a malformed target.
        const auto raw = version.substr(0, header_scan::find_crlf(version));
        throw parse_failure{raw.find(' ') == std::string_view::npos ? 505U : 400U};
    }
    if (connect)
    {
        if (!http_url::valid_connect_authority(target))
        {
            throw parse_failure{400};
        }
        result.form = http::target_form::authority;
    }
    else if (target == "*")
    {
        // RFC 9112 section 3.2.4: the asterisk form is only for a server-wide OPTIONS.
        if (result.method != "OPTIONS")
        {
            throw parse_failure{400};
        }
        result.form = http::target_form::asterisk;
    }
    assign_target(result, target);
    assign_input(result.version, version.substr(0, suffix.size() - 2));
    auto fields = version.substr(suffix.size());
    auto& frame = incoming.frame;
    if (previous && (!current || fields.empty() || fields.size() > previous->storage.size()))
    {
        previous = nullptr;
    }
    // The version, field limits and complete wire image have to match.
    // A field-only match never grants a match of the request line.
    auto* sections = previous;
    if (http::detail::cache_request_fields && (!sections || !sections->used) && current && !fields.empty()
        && fields.size() <= 128)
    {
        static thread_local batch_fields validated;
        sections = &validated;
    }
    if (const auto* hit = sections ? sections->find_fields(fields) : nullptr)
    {
        // The worker may also serve listeners with stricter field limits.
        if (hit->count > bounds.max_header_fields)
        {
            throw parse_failure{431};
        }
        if (previous == sections)
        {
            previous->remember_line(*hit, head, fields, result);
        }
        else if (previous && previous->begin(head, fields, result))
        {
            // Seed an empty pipeline from this worker's validated section.
            // Rebase the descriptors into the batch before any call can
            // re-enter the server or evict the worker's copy.
            std::copy_n(sections->fields.data() + hit->offset, hit->count, previous->fields.data());
            previous->commit(hit->frame, hit->count);
        }
        restore_fields(result.headers, *sections, *hit);
        frame = hit->frame;
    }
    else
    {
        std::array<batch_fields::location, 4> captured{};
        std::span<batch_fields::location> offsets;
        if (previous)
        {
            if (previous->begin(head, fields, result))
            {
                offsets = std::span(previous->fields).subspan(previous->end);
            }
        }
        else if (sections)
        {
            offsets = captured;
        }
        // begin() may rebase fields into the cache. Parse from the receive
        // itself, computing offsets relative to the same field bytes.
        const auto wire = received.bytes.substr(head.size() - fields.size());
        parse_request_fields(
            frame,
            result.headers,
            current,
            wire,
            wire.size() - fields.size(),
            bounds.max_header_fields,
            offsets,
            site
        );
        if (previous && !offsets.empty())
        {
            previous->commit(frame, result.headers.size());
        }
        else if (!previous && sections)
        {
            sections->save_section(fields, result.headers, frame, offsets);
        }
    }
    pending.consume(received);
    if (!target.starts_with('/') && !connect && target != "*")
    {
        try
        {
            if (result.target.find('#') != std::string::npos)
            {
                throw parse_failure{400};
            }
            // An OPTIONS whose absolute URI has neither path nor query asks about the server as a whole, which a
            // proxy forwards as "*" (RFC 9112 section 3.2.4).
            const bool server_wide =
                result.method == "OPTIONS"
                && result.target.find_first_of("/?", result.target.find("://") + 3) == std::string::npos;
            auto url = http_url::parse_url(result.target);
            result.headers.erase_if([](const auto& field) { return iequals(field.name, "host"); });
            result.headers.push_back({"Host", url.authority});
            result.target = server_wide ? std::string("*") : std::move(url.target);
            result.form = http::target_form::absolute;
            result.target_scheme = url.secure ? "https" : "http";
            result.target_authority = std::move(url.authority);
            incoming.authority_default_port = url.secure ? 443 : 80;
        }
        catch (const std::invalid_argument&)
        {
            throw parse_failure{400};
        }
    }

    if (connect && (frame.chunked || frame.length.value_or(0)))
    {
        throw parse_failure{400};
    }
    result.keep_alive = frame.keep_alive;
    result.chunked = frame.chunked;
    return current;
}

// GCC can lose the task handle when both arms of a conditional expression use co_await.
template <class Transport, class Window>
task<std::optional<received_head>> read_request_head(
    Transport& stream,
    std::string& pending,
    Window& window,
    const limits& bounds,
    bool& head_request,
    pace::deadline when
)
{
    // Keep completion state in the head reader, without reserving it on a readiness backend.
    auto reading = [&]
    {
        if constexpr (std::is_same_v<Window, request_window>)
        {
            if (tcp::read_hint::completion(stream))
            {
                return read_head<true>(stream, pending, window, bounds.max_header_bytes, &head_request);
            }
            return read_head(stream, pending, window, bounds.max_header_bytes, &head_request);
        }
        else
        {
            // TLS authenticates a whole record before lending plaintext.
            // Take its available bytes in one view, still capped by the
            // configured header limit. No second read or larger buffer.
            request_window::release_empty(pending);
            return read_head(stream, pending, window, bounds.max_header_bytes, &head_request, nullptr, 16384);
        }
    }();
    if (when.time() != pace::deadline::clock::time_point::max())
    {
        return with_deadline(when, std::move(reading));
    }
    return reading;
}

void validate_output_field(const header_field& field)
{
    if (!valid_token(field.name) || !valid_value(field.value))
    {
        throw std::invalid_argument("invalid HTTP header");
    }
}

bool managed_field(std::string_view name)
{
    return iequals(name, "content-length") || iequals(name, "transfer-encoding") || iequals(name, "connection")
           || iequals(name, "trailer");
}

// Run application code only after validating framing and size. A decorator cannot
// change the status, body policy or the framing PACE will generate.
void edit_forwarded_fields(forwarded_head& output, response& result, const framing& frame)
{
    auto fields = std::exchange(result.headers, {});
    try
    {
        (*output.edit)(result.status, fields);
        for (const auto& field : fields)
        {
            validate_output_field(field);
            if (http::hop_field(field.name) || frame.nominates(field.name))
            {
                throw response_header_error{};
            }
            output.append(field.name, field.value);
        }
    }
    catch (...)
    {
        throw response_header_error{};
    }
}

std::string trailer_declaration(const header_map& trailers)
{
    std::string result;
    for (const auto& field : trailers)
    {
        validate_output_field(field);
        if (forbidden_trailer(field.name))
        {
            throw std::invalid_argument("forbidden HTTP trailer");
        }
        if (!result.empty())
        {
            result += ", ";
        }
        result += field.name;
    }
    return result.empty() ? "" : "Trailer: " + result + "\r\n";
}

void append_chunk(std::string& result, std::string_view body)
{
    if (!body.empty())
    {
        std::array<char, 2 * sizeof(std::size_t)> hex{};
        const auto [end, error] = std::to_chars(hex.data(), hex.data() + hex.size(), body.size(), 16);
        if (error != std::errc{})
        {
            throw std::length_error("HTTP body length");
        }
        result.append(hex.data(), end);
        result += "\r\n";
        result += body;
        result += "\r\n";
    }
}

std::string encode_chunks(std::string_view body, const header_map& trailers)
{
    std::string result;
    append_chunk(result, body);
    result += "0\r\n";
    for (const auto& field : trailers)
    {
        result.append(field.name).append(": ").append(field.value).append("\r\n");
    }
    result += "\r\n";
    return result;
}

template <class Transport>
constexpr bool gather_body =
#ifndef _WIN32
    std::is_same_v<Transport, tcp::stream>;
#else
    false;
#endif

template <class Transport>
constexpr bool gather_response = gather_body<Transport>
#ifdef PACE_HAS_TLS
                                 || std::is_base_of_v<tls::stream, Transport>
#endif
    ;

template <class Transport>
task<void> write_parts(
    Transport& stream,
    std::string_view head,
    [[maybe_unused]] std::string_view body,
    [[maybe_unused]] std::size_t* progress = nullptr
)
{
#ifdef PACE_HAS_TLS
    if constexpr (std::is_base_of_v<tls::stream, Transport>)
    {
        return tls::detail::driver::write_parts(stream, head, body);
    }
#endif
#ifndef _WIN32
    if constexpr (std::is_same_v<Transport, tcp::stream>)
    {
        if (!body.empty() || progress)
        {
            return tcp::gather_write::send(stream, pace::as_bytes(head), pace::as_bytes(body), progress);
        }
    }
#endif
    return stream.write_all(pace::as_bytes(head));
}

// Keep one validated HTTP/1 head per thread, never the body. Adjust the
// length digits for each payload and refresh the Date before copying.
struct response_prefix
{
    static constexpr std::size_t inline_limit = 128;
    std::string wire, type;
    std::time_t second{};
    std::size_t length{}, length_offset{}, length_digits{};
    unsigned status{};
    bool keep_alive{};

    static response_prefix& local()
    {
        static thread_local response_prefix last;
        return last;
    }

    bool prepare(const response& reply, bool persistent, std::size_t size)
    {
        if (!status || status != reply.status || keep_alive != persistent || type != reply.content_type)
        {
            return false;
        }
        // In independent parsing mode only the constant fields and Date
        // can carry over. Generate the framing from this response each time.
        if (!http::detail::cache_request_fields || length != size)
        {
            // No caller borrows the worker's bytes across a suspension.
            // Replace just the decimal digits. Date is addressed from the end.
            std::array<char, std::numeric_limits<std::size_t>::digits10 + 1> digits{};
            const auto [end, error] = std::to_chars(digits.data(), digits.data() + digits.size(), size);
            if (error != std::errc{})
            {
                return false;
            }
            const auto count = static_cast<std::size_t>(end - digits.data());
            if (count == length_digits)
            {
                std::copy_n(digits.data(), count, wire.data() + length_offset);
            }
            else
            {
                wire.replace(length_offset, length_digits, digits.data(), count);
                length_digits = count;
            }
            length = size;
        }
        return true;
    }

    // The caller must copy this worker-local prefix before suspending.
    static std::string_view inline_head(const response& reply)
    {
        if (reply.shared_body || reply.chunked || !reply.headers.empty() || !reply.trailers.empty()
            || reply.body.size() > inline_limit)
        {
            return {};
        }
        auto& last = local();
        if (!last.prepare(reply, true, reply.body.size()))
        {
            return {};
        }
        return http::date_field::refresh_http1(last.wire, last.second);
    }

#if defined(__linux__)
    // The next receive cannot start until the write completes. Keep the
    // validated prefix and this response's length and body together
    // in the consumed receive window, never in shared storage across a wait.
    static std::string_view copy_inline(request_window& window, const response& reply)
    {
        const auto head = inline_head(reply);
        if (head.empty())
        {
            return {};
        }
        // A short request can have a longer inline reply. Keep room for it
        // on subsequent receives instead of shrinking and growing each time.
        const auto size = head.size() + reply.body.size();
        if (size > short_head_window && size <= idle_head_window && window.preferred <= idle_head_window)
        {
            window.preferred = idle_head_window;
            window.short_heads = 0;
        }
        if (size > window.capacity)
        {
            return {};
        }
        auto* const body = std::ranges::copy(pace::as_bytes(head), window.bytes.get()).out;
        std::ranges::copy(pace::as_bytes(reply.body), body);
        return as_string_view({window.bytes.get(), size});
    }
#endif
};

std::string_view encode_response(
    std::string& output,
    const response& result,
    bool keep_alive,
    bool head_request,
    bool http10 = false,
    std::optional<std::uint64_t> streamed_length = {},
    bool open_length = false,
    bool separate_body = false,
    bool date = true
)
{
    const auto payload = result.body_view();
    if (result.status < 200 || result.status > 599)
    {
        throw std::invalid_argument("HTTP final response status must be in [200, 599]");
    }
    if (!valid_value(result.content_type))
    {
        throw std::invalid_argument("invalid HTTP content type");
    }
    if ((streamed_length || open_length) && (!payload.empty() || result.chunked || !result.trailers.empty()))
    {
        throw std::invalid_argument("streamed responses require an empty body and Content-Length framing");
    }
    const bool omit_length = result.status == 204 || result.status == 304;
    const bool no_body = omit_length || result.status == 205;
    if (!result.trailers.empty() && (!result.chunked || http10))
    {
        throw std::invalid_argument("trailers require an HTTP/1.1 chunked body");
    }
    const bool chunked = (result.chunked || open_length) && !no_body && !http10;

    auto& last = response_prefix::local();
    const bool simple = separate_body && date && !streamed_length && !open_length && !head_request && !no_body
                        && !result.chunked && result.headers.empty() && result.content_type.size() <= 128;
    if (simple && last.prepare(result, keep_alive, payload.size()))
    {
        output.reserve(232 + result.content_type.size());
        output.assign(http::date_field::refresh_http1(last.wire, last.second));
        return payload;
    }

    const auto declared = trailer_declaration(result.trailers);
    output.clear();
    std::size_t capacity = 232 + result.content_type.size();
    for (const auto& field : result.headers)
    {
        capacity += field.name.size() + field.value.size() + 4;
    }
    if ((!separate_body || chunked) && !open_length && !streamed_length && !head_request && !no_body)
    {
        capacity += payload.size();
    }
    output.reserve(capacity);
    output.append("HTTP/1.1 ")
        .append(std::to_string(result.status))
        .append(" ")
        .append(reason(result.status))
        .append("\r\n");
    std::size_t length_offset{};
    std::size_t length_digits{};
    if (chunked)
    {
        output += "Transfer-Encoding: chunked\r\n" + (head_request ? std::string{} : declared);
    }
    else if (result.status == 304 && result.representation_length)
    {
        output.append("Content-Length: ").append(std::to_string(*result.representation_length)).append("\r\n");
    }
    else if (!omit_length && (!open_length || result.status == 205))
    {
        const auto length = result.status == 205                           ? 0
                            : head_request && result.representation_length ? *result.representation_length
                                                                           : streamed_length.value_or(payload.size());
        const auto digits = std::to_string(length);
        output.append("Content-Length: ");
        length_offset = output.size();
        length_digits = digits.size();
        output.append(digits).append("\r\n");
    }
    const auto type_begin = output.size();
    if (!result.content_type.empty() && result.status != 204)
    {
        output.append("Content-Type: ").append(result.content_type).append("\r\n");
    }
    auto type_size = output.size() - type_begin;
    bool type_overridden = false;
    bool handler_dated = false;
    bool upgrade_named = false;
    output += "Connection: ";
    auto connection_options = output.size();
    output += keep_alive ? "keep-alive\r\n" : "close\r\n";
    for (const auto& field : result.headers)
    {
        validate_output_field(field);
        const std::string_view name = field.name;
        if (name.size() == 7 && iequals(name, "upgrade") && !std::exchange(upgrade_named, true))
        {
            // A response that advertises Upgrade (a 426, say) names it in Connection too (RFC 9110 section 7.8).
            output.insert(connection_options, "upgrade, ");
        }
        if (name.size() == 12 && iequals(name, "content-type"))
        {
            // A Content-Type among the header fields replaces response::content_type; only the first is sent.
            if (std::exchange(type_overridden, true))
            {
                continue;
            }
            connection_options -= type_size;
            output.erase(type_begin, std::exchange(type_size, 0));
            if (field.value.empty() || result.status == 204)
            {
                continue;
            }
        }
        else if (name.size() == 4 && iequals(name, "date"))
        {
            // A handler's Date replaces the server's; only the first is sent.
            if (std::exchange(handler_dated, true))
            {
                continue;
            }
            date = false;
        }
        else if (managed_field(name))
        {
            throw std::invalid_argument("HTTP framing fields are managed by PACE");
        }
        output.append(name).append(": ").append(field.value).append("\r\n");
    }
    const auto second = date ? http::date_field::append(output) : std::time_t{};
    output += "\r\n";
    if (simple)
    {
        last.status = 0;
        last.wire = output;
        last.second = second;
        last.type = result.content_type;
        last.keep_alive = keep_alive;
        last.length = payload.size();
        last.length_offset = length_offset;
        last.length_digits = length_digits;
        last.status = result.status;
    }
    if (!open_length && !streamed_length && !head_request && !no_body)
    {
        if (chunked)
        {
            output += encode_chunks(payload, result.trailers);
        }
        else if (separate_body)
        {
            return payload;
        }
        else
        {
            output += payload;
        }
    }
    return {};
}

std::string_view encode_request(
    const request& outgoing,
    std::string& result,
    bool upgrade = false,
    bool separate_body = false,
    bool parsed_fields = false,
    const http::request_stream* streaming = nullptr,
    bool omit_keep_alive = false
)
{
    const auto version = outgoing.version.empty() ? std::string_view("HTTP/1.1") : std::string_view(outgoing.version);
    if (!valid_token(outgoing.method) || outgoing.method == "CONNECT" || !header_scan::valid_target(outgoing.target)
        || (version != "HTTP/1.1" && version != "HTTP/1.0"))
    {
        throw std::invalid_argument("invalid HTTP request line");
    }
    if ((!outgoing.trailers.empty() && !outgoing.chunked) || (outgoing.chunked && version != "HTTP/1.1"))
    {
        throw std::invalid_argument("trailers/chunks require HTTP/1.1 chunked framing");
    }
    bool host = false;
    std::size_t capacity = 128 + outgoing.method.size() + outgoing.target.size();
    if (!separate_body || outgoing.chunked)
    {
        capacity += outgoing.body.size();
    }
    for (const auto& field : outgoing.headers)
    {
        capacity += field.name.size() + field.value.size() + 4;
    }
    result.reserve(capacity);
    result.append(outgoing.method).append(" ").append(outgoing.target).append(" ").append(version).append("\r\n");
    for (const auto& field : outgoing.headers)
    {
        // Unchanged fields from the internal HTTP/1 forwarding route were checked by
        // parse_field. Host is installed by the gateway and is checked below.
        if (!parsed_fields || iequals(field.name, "host"))
        {
            validate_output_field(field);
        }
        if (managed_field(field.name) || iequals(field.name, "expect") || (!upgrade && iequals(field.name, "upgrade")))
        {
            throw std::invalid_argument("HTTP framing/upgrade/expect header is managed or unsupported");
        }
        if (iequals(field.name, "host"))
        {
            if (host || !http::multiplex_fields::valid_host_field(field.value))
            {
                throw std::invalid_argument("invalid HTTP Host");
            }
            host = true;
        }
        result.append(field.name).append(": ").append(field.value).append("\r\n");
    }
    if (!host && version == "HTTP/1.1")
    {
        throw std::invalid_argument("HTTP/1.1 client requires Host");
    }
    if (upgrade)
    {
        result += "Connection: Upgrade\r\n";
    }
    else if (!outgoing.keep_alive)
    {
        result += "Connection: close\r\n";
    }
    else if (!omit_keep_alive || version != "HTTP/1.1")
    {
        result += "Connection: keep-alive\r\n";
    }
    if (outgoing.chunked)
    {
        result += "Transfer-Encoding: chunked\r\n" + trailer_declaration(outgoing.trailers);
    }
    else if (streaming && streaming->content_length)
    {
        result.append("Content-Length: ").append(std::to_string(*streaming->content_length)).append("\r\n");
    }
    else if (outgoing.body.empty())
    {
        result += "Content-Length: 0\r\n";
    }
    else
    {
        result.append("Content-Length: ").append(std::to_string(outgoing.body.size())).append("\r\n");
    }
    result += "\r\n";
    if (streaming)
    {
        return {};
    }
    if (outgoing.chunked)
    {
        result += encode_chunks(outgoing.body, outgoing.trailers);
    }
    else if (separate_body)
    {
        return outgoing.body;
    }
    else
    {
        result += outgoing.body;
    }
    return {};
}

// Bound uninterrupted TCP work on either side of a buffered HTTP exchange.
constexpr std::size_t tcp_quantum = forwarded_head::relay_quantum;

// Read split messages directly into their final storage. Keep read-ahead
// bounded on a persistent connection, even after a large upload. The caller
// checks the total length before appending a chunk to an existing body.
template <class Transport>
task<void> read_fixed_body(
    Transport& stream,
    received_head head,
    std::string& pending,
    std::size_t length,
    std::string& body,
    std::size_t prefix
)
{
    constexpr std::size_t block = std::size_t{64} * 1024;
    auto offset = prefix + head.bytes.size() - head.size;
    const auto first = offset ? block : head_window;
    auto end = offset + std::min(first, length - offset);
    if (!prefix && length <= http::response_body_buffer::maximum)
    {
        http::response_body_buffer::prepare_overwrite(body, end);
    }
    else
    {
        body.resize(end);
    }
    head.bytes.copy(body.data() + prefix, offset - prefix, head.size);
    head.consume(pending, offset - prefix); // Release any borrowed TLS view before the next read.
    auto turn_start = offset;
    while (offset < length)
    {
        while (offset < end)
        {
            const auto destination = pace::as_writable_bytes(std::span(body).subspan(offset));
            auto read = [&]
            {
                if constexpr (std::is_same_v<Transport, tcp::stream>)
                {
                    // When the head filled its window, the rest is often already
                    // queued. Try the nonblocking read before another ring trip.
                    if (destination.size() >= 16384 && offset != 0
                        && stream.context().backend() == io_backend::io_uring)
                    {
                        return pace::detail::interruptible_access::read(stream, destination);
                    }
                }
                return stream.read_some(destination);
            };
            const auto count = co_await read();
            if (!count)
            {
                throw parse_failure{400};
            }
            offset += count;
        }
        // Bound growth by actual progress, even for a very large Content-Length.
        if (end < length)
        {
            if constexpr (std::is_same_v<Transport, tcp::stream>)
            {
                if (offset - turn_start >= tcp_quantum)
                {
                    co_await stream.context().yield();
                    turn_start = offset;
                }
            }
            // Avoid repeatedly copying a growing string. Only reserve after a full block and at least an
            // eighth of the body have arrived. Keep the same read windows and incremental growth above 1 MiB.
            constexpr std::size_t reserve_limit = std::size_t{1024} * 1024;
            if (length <= reserve_limit && offset >= block && offset >= length / 8 && body.capacity() < length)
            {
                body.reserve(length);
            }
            end += std::min(block, length - end);
            body.resize(end);
        }
    }
}

template <class Transport>
task<void> read_close_delimited_body(Transport& stream, std::string& pending, std::size_t maximum, std::string& body)
{
    if (pending.size() > maximum)
    {
        throw parse_failure{413};
    }
    body = std::move(pending);
    pending.clear();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): scratch buffer; zeroing costs a memset per read
    std::array<char, 8192> buffer; // Only bytes returned by read_some are consumed.
    for (;;)
    {
        const auto count = co_await stream.read_some(pace::as_writable_bytes(buffer));
        if (!count)
        {
            break;
        }
        if (count > maximum - body.size())
        {
            throw parse_failure{413};
        }
        body.append(buffer.data(), count);
    }
}

// A response keeps its size class across all handoffs, including short tails
// and would-block. Never lend the smaller spare to a full-sized read.
constexpr std::size_t gateway_capacity = http::response_body_buffer::maximum;
constexpr std::size_t shared_capacity = gateway_capacity / 2;

std::unique_ptr<std::byte[]>& gateway_spare(std::size_t window)
{
    thread_local std::array<std::unique_ptr<std::byte[]>, 2> spares;
    return spares[window > shared_capacity ? 1 : 0];
}

struct client_flow
{
    http::request_stream& body;
    gateway_body* gateway = nullptr;
    cancellation_source* upload = nullptr;
    bool complete = false;
};

template <class Transport>
task<void> deliver_response(Transport&, std::string&, const received_head&, framing&, limits, response&, client_flow&);

template <class Transport>
task<void> read_response(
    Transport& stream,
    response& result,
    std::string& pending,
    limits bounds,
    std::string_view method,
    bool upgrade = false,
    bool* response_started = nullptr,
    const response_head_handler& on_informational = {},
    std::string* connection_window = nullptr,
    forwarded_head* forwarding = nullptr,
    client_flow* flow = nullptr
)
{
    std::string temporary_window;
    auto& window = connection_window ? *connection_window : temporary_window;
    for (std::size_t informational = 0;;)
    {
        const bool compact = forwarding && std::exchange(forwarding->compact_read, false);
        auto initial_window = compact ? compact_head_window : head_window;
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            if (!compact && flow && flow->gateway && flow->gateway->window)
            {
                initial_window = gateway_head_window;
            }
        }
        auto received = co_await read_head(
            stream,
            pending,
            window,
            bounds.max_header_bytes,
            nullptr,
            response_started,
            initial_window
        );
        if (!received || received->error_status)
        {
            throw parse_failure{received ? received->error_status : 400U};
        }
        const auto head = received->fields();
        const auto end = header_scan::find_crlf(head);
        const auto first = head.substr(0, end);
        if (first.size() < 13 || (first.substr(0, 8) != "HTTP/1.1" && first.substr(0, 8) != "HTTP/1.0")
            || first[8] != ' ' || first[12] != ' ' || !valid_value(first.substr(13)))
        {
            throw parse_failure{400};
        }
        result = response{.body = {}, .content_type = {}};
        result.version = first.substr(0, 8);
        const auto [finish, error] = std::from_chars(first.data() + 9, first.data() + 12, result.status);
        if (error != std::errc{} || finish != first.data() + 12 || result.status < 100 || result.status > 599)
        {
            throw parse_failure{400};
        }
        const auto fields = head.substr(end + 2);
        const bool representation_only =
            result.status == 304 || (method == "HEAD" && result.status >= 200 && result.status != 204);
        framing frame;
        if (forwarding && result.status >= 200)
        {
            frame = parse_forwarded_fields(result, *forwarding, fields, bounds.max_header_fields, representation_only);
        }
        else
        {
            parse_fields(result.headers, fields, bounds.max_header_fields);
            frame = parse_framing(result.headers, result.version, {.representation_only = representation_only});
            if (const auto* type = result.headers.find(header_names::content_type); type != result.headers.end())
            {
                result.content_type = type->value;
                result.headers.erase_if([](const header_field& field) { return iequals(field.name, "content-type"); });
            }
        }
        result.chunked = frame.chunked;
        result.close = !frame.keep_alive;
        if (result.status < 200)
        {
            received->consume(pending);
            if (result.status == 101 && upgrade && !frame.length && !frame.chunked && result.version == "HTTP/1.1")
            {
                co_return;
            }
            if (result.status == 101 || frame.length || frame.chunked
                || ++informational > bounds.max_informational_responses)
            {
                throw parse_failure{400};
            }
            if (on_informational)
            {
                co_await on_informational(result);
            }
            continue;
        }
        if (result.status == 204 && (frame.length || frame.chunked))
        {
            throw parse_failure{400};
        }
        const bool no_body = method == "HEAD" || result.status == 204 || result.status == 304;
        if (!no_body && !flow && frame.length && *frame.length > bounds.max_body_bytes)
        {
            throw parse_failure{413};
        }
        if (forwarding && forwarding->edit)
        {
            edit_forwarded_fields(*forwarding, result, frame);
        }
        if (no_body || flow)
        {
            if (no_body)
            {
                result.representation_length = frame.representation_length;
                frame.length = 0;
                frame.chunked = false;
            }
            if (flow)
            {
                if (flow->upload)
                {
                    flow->upload->request_cancellation();
                }
                co_await deliver_response(stream, pending, *received, frame, bounds, result, *flow);
            }
            else
            {
                received->consume(pending);
            }
            co_return;
        }
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            if (forwarding && forwarding->relay_threshold && frame.length
                && *frame.length >= forwarding->relay_threshold && result.status == 200 && result.version == "HTTP/1.1"
                && !frame.chunked)
            {
                forwarding->compact_read = received->size <= compact_head_window && *frame.length > head_window;
                received->consume(pending);
                co_await forwarding->relay(stream, result, pending, *frame.length);
                co_return;
            }
        }
        if (frame.length && *frame.length <= received->bytes.size() - received->size)
        {
            // Both arrived in one read. Copy directly from behind the head, then consume them
            // together so the body is never slid through pending. Preserve any surplus.
            const auto body = received->bytes.substr(received->size, *frame.length);
            if (forwarding && result.status == 200 && forwarding->try_append_body(body))
            {
                received->consume(pending, *frame.length);
                co_return;
            }
            if (forwarding)
            {
                http::response_body_buffer::acquire(result.body, *frame.length);
            }
            result.body.assign(body);
            received->consume(pending, *frame.length);
        }
        else if (frame.length && (forwarding || *frame.length >= http::response_body_buffer::maximum))
        {
            if (forwarding)
            {
                // A short head lets the next exchange read more bytes directly into their final storage.
                forwarding->compact_read = received->size <= compact_head_window && *frame.length > head_window;
            }
            co_await read_fixed_body(stream, *received, pending, *frame.length, result.body);
        }
        else
        {
            received->consume(pending);
            if (frame.chunked || frame.length)
            {
                co_await read_body(stream, pending, frame, bounds, bounds.max_body_bytes, result.body, result.trailers);
            }
            else
            {
                result.close = true;
                co_await read_close_delimited_body(stream, pending, bounds.max_body_bytes, result.body);
            }
        }
        if (result.status == 205 && !result.body.empty())
        {
            throw parse_failure{400};
        }
        co_return;
    }
}

// The same indexed queue also stores the reactor's sleeping tasks.
struct phase_alarm
{
    std::chrono::steady_clock::time_point deadline{};
    std::size_t heap_index = std::numeric_limits<std::size_t>::max();
};

// A phase deadline covers a head, request or response. Starting a later
// phase need only update its end. A wakeup for an earlier phase then
// schedules the new deadline without timing out the current request.
class phase_deadline : private phase_alarm
{
public:
    phase_deadline() = default;

    template <class Transport>
    phase_deadline(Transport& stream, std::optional<std::chrono::milliseconds> duration)
        : phase_deadline()
    {
        // If the reactor stops between inserting this node and arming its
        // callback, construction must unwind through detach().
        start(stream, duration);
    }

    template <class Transport>
    void start(Transport& stream, std::optional<std::chrono::milliseconds> limit)
    {
        start(stream, limit, limit ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{});
    }

    /// Starts a phase that began at `now`, which the caller read from steady_clock. A server reads the clock once
    /// for the deadlines it starts together.
    template <class Transport>
    void start(
        Transport& stream,
        std::optional<std::chrono::milliseconds> limit,
        std::chrono::steady_clock::time_point now
    )
    {
        active_ = false;
        expired_ = false;
        if (!limit)
        {
            close_ = {};
            return;
        }
        const auto duration = *limit;
        close_ = [](void* target) { static_cast<Transport*>(target)->close(); };
        target_ = &stream;
        const auto room = std::chrono::steady_clock::time_point::max() - now;
        end_ = duration >= std::chrono::duration_cast<std::chrono::milliseconds>(room)
                   ? std::chrono::steady_clock::time_point::max()
                   : now + duration;
        if (duration.count() <= 0)
        {
            check();
        }
        active_ = true;
        if (!armed() || deadline > end_)
        {
            // A session stays on its reactor. An idle TCP handoff starts
            // a fresh session after this one has been destroyed.
            if (!timers_)
            {
                timers_ = queue::of(stream.context());
            }
            arm(end_);
        }
    }

    void pause() noexcept
    {
        active_ = false;
    }

    void resume()
    {
        if (!close_)
        {
            return;
        }
        check();
        active_ = true;
        if (!armed() || deadline > end_)
        {
            arm(end_);
        }
    }

    phase_deadline(const phase_deadline&) = delete;
    phase_deadline& operator=(const phase_deadline&) = delete;

    ~phase_deadline()
    {
        detach();
    }

    [[nodiscard]] bool expired() const noexcept
    {
        return close_ && (expired_ || std::chrono::steady_clock::now() >= end_);
    }

    // A terminal write cannot overlap the next read. Reuse the connection
    // timer only if we would not add one solely to monitor this write.
    [[nodiscard]] bool can_watch_write(std::optional<std::chrono::milliseconds> limit) const noexcept
    {
        return !limit || armed();
    }

    void finish_write()
    {
        pause();
        // The socket may have completed promptly even if dispatch ran late.
        // Report a stall only when the timer actually closed the connection.
        if (expired_)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP send timeout expired");
        }
    }

    void check()
    {
        if (expired())
        {
            close();
            throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP deadline expired");
        }
    }

private:
    using time_point = std::chrono::steady_clock::time_point;
    using heap = pace::detail::indexed_timer_queue<phase_deadline>;
    friend heap;

    // Each context arms a single callback for the earliest HTTP/1 phase.
    // Handling one entry per callback preserves the reactor's limit on
    // the number of deadlines dispatched per turn.
    struct queue
    {
        explicit queue(io_context& context) noexcept
            : io(context)
        {
        }

        static std::shared_ptr<queue> of(io_context& io)
        {
            static const std::shared_ptr<const int> key = std::make_shared<int>(0);
            return std::static_pointer_cast<queue>(io.local_state(key, [&io] { return std::make_shared<queue>(io); }));
        }

        void schedule()
        {
            const auto earliest = entries.top()->deadline;
            if (!scheduled || earliest < armed_at)
            {
                timer = io.call_at(earliest, [this] { dispatch(); });
                armed_at = earliest;
                scheduled = true;
            }
        }

        void dispatch()
        {
            // Removing the previous front may leave an earlier wakeup.
            // Recheck the exact time before taking the new front.
            scheduled = false;
            auto* due = entries.top();
            if (due->deadline > armed_at)
            {
                schedule();
                return;
            }
            entries.pop();
            if (!entries.empty())
            {
                schedule();
            }
            else
            {
                release_idle();
            }
            // Closing a transport may remove this or other sessions.
            due->fire();
        }

        void release_idle() noexcept
        {
            if (entries.heap.capacity() > 256)
            {
                entries = {};
            }
        }

        io_context& io;
        heap entries;
        io_context::timer_handle timer;
        time_point armed_at{};
        bool scheduled = false;
    };

    bool armed() const noexcept
    {
        return heap_index != std::numeric_limits<std::size_t>::max();
    }

    void detach() noexcept
    {
        if (armed() && timers_->entries.erase(this) && timers_->entries.empty())
        {
            timers_->timer.cancel();
            timers_->scheduled = false;
            timers_->release_idle();
        }
    }

    void arm(time_point when)
    {
        if (armed())
        {
            (void)timers_->entries.erase(this);
        }
        deadline = when;
        timers_->entries.push(this);
        timers_->schedule();
    }

    void fire()
    {
        if (!active_ || !close_)
        {
            return;
        }
        if (std::chrono::steady_clock::now() < end_)
        {
            arm(end_);
            return;
        }
        expired_ = true;
        close();
    }

    void close() const
    {
        close_(target_);
    }

    void (*close_)(void*) = nullptr;
    void* target_ = nullptr;
    time_point end_{};
    bool active_ = false, expired_ = false;
    std::shared_ptr<queue> timers_;
};

class send_stall;

// One timer per context watches the response writes in flight on it. By default the next tick checks for an empty
// list so a busy context arms it about once per period. Low CPU disarms it when the last writer leaves.
struct stall_ticker
{
    explicit stall_ticker(io_context& context) noexcept
        : io(context)
        , cancel_when_idle(pace::detail::limits_for(context.profile()).cancel_idle_http_timers)
    {
    }

    static std::shared_ptr<stall_ticker> of(io_context& io)
    {
        static const std::shared_ptr<const int> key = std::make_shared<int>(0);
        if (auto* found = static_cast<stall_ticker*>(io.find_local_state(key.get())))
        {
            return found->self.lock();
        }
        auto created = std::make_shared<stall_ticker>(io);
        created->self = created;
        (void)io.local_state(key, [&created]() -> std::shared_ptr<void> { return created; });
        return created;
    }

    void arm()
    {
        armed = true;
        timer = io.call_after(period, [this] { fire(); });
    }

    void fire();

    io_context& io;
    const bool cancel_when_idle;
    std::weak_ptr<stall_ticker> self;
    send_stall* writers = nullptr;
    // A quarter of the shortest send timeout seen on the context.
    std::chrono::milliseconds period = std::chrono::milliseconds::max();
    bool armed = false;
    io_context::timer_handle timer;
};

// The send timeout of a connection: closes it when a response write makes no progress for the limit. A write
// links itself to the context's ticker while it is in flight and counts its steps; the ticker compares the counts.
// A response that the transport takes at once therefore reads no clock and arms no timer of its own.
class send_stall
{
public:
    // The server session owns the ticker. Only the active response needs a writer node.
    template <class Transport>
    send_stall(Transport& stream, stall_ticker* ticker, std::optional<std::chrono::milliseconds> limit)
        : close_([](void* target) { static_cast<Transport*>(target)->close(); })
        , target_(&stream)
        , ticker_(ticker)
        , limit_(limit.value_or(std::chrono::milliseconds{}))
    {
    }

    send_stall(const send_stall&) = delete;
    send_stall& operator=(const send_stall&) = delete;

    ~send_stall()
    {
        unlink();
    }

    static std::shared_ptr<stall_ticker> watch(io_context& io, std::optional<std::chrono::milliseconds> limit)
    {
        if (!limit)
        {
            return {};
        }
        auto ticker = stall_ticker::of(io);
        const auto period = std::max(*limit / 4, std::chrono::milliseconds(1));
        if (period < ticker->period)
        {
            ticker->period = period;
            if (ticker->armed)
            {
                ticker->arm();
            }
        }
        return ticker;
    }

    /// A write starts.
    void begin()
    {
        if (!ticker_ || linked_)
        {
            return;
        }
        ++steps_;
        linked_ = true;
        previous_ = nullptr;
        next_ = ticker_->writers;
        if (next_)
        {
            next_->previous_ = this;
        }
        ticker_->writers = this;
        if (!ticker_->armed)
        {
            ticker_->arm();
        }
    }

    /// The transport took part of the write.
    void progress() noexcept
    {
        ++steps_;
    }

    /// The write ended or failed; throws if the timeout closed the connection meanwhile, which replaces the error
    /// of the closed transport.
    void end()
    {
        unlink();
        check();
    }

    void check() const
    {
        if (expired_)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP send timeout expired");
        }
    }

    /// Bytes of one write on a transport that reports no partial progress: what a reader must take in each
    /// timeout period there. TLS seals and sends at most this much at a time anyway.
    static constexpr std::size_t step = std::size_t{64} * 1024;

private:
    friend struct stall_ticker;

    void unlink() noexcept
    {
        if (!std::exchange(linked_, false))
        {
            return;
        }
        if (previous_)
        {
            previous_->next_ = next_;
        }
        else
        {
            ticker_->writers = next_;
            if (!next_ && ticker_->cancel_when_idle && ticker_->armed)
            {
                ticker_->timer.cancel();
                ticker_->armed = false;
            }
        }
        if (next_)
        {
            next_->previous_ = previous_;
        }
    }

    void (*close_)(void*) = nullptr;
    void* target_ = nullptr;
    stall_ticker* ticker_;
    send_stall* previous_ = nullptr;
    send_stall* next_ = nullptr;
    std::chrono::milliseconds limit_{};
    std::chrono::steady_clock::time_point since_{};
    std::uint64_t steps_ = 0, seen_ = 0;
    bool linked_ = false, expired_ = false;
};

void stall_ticker::fire()
{
    armed = false;
    const auto now = std::chrono::steady_clock::now();
    for (auto* writer = writers; writer; writer = writer->next_)
    {
        if (writer->expired_)
        {
            continue;
        }
        if (writer->steps_ != writer->seen_)
        {
            writer->seen_ = writer->steps_;
            writer->since_ = now;
        }
        else if (now - writer->since_ >= writer->limit_)
        {
            // The pending write fails and unlinks the writer when its coroutine resumes, never inside close().
            writer->expired_ = true;
            writer->close_(writer->target_);
        }
    }
    if (writers)
    {
        arm();
    }
}

// What `socket` takes of `first` and then `second` without waiting; 0 when it would block.
std::size_t send_now(tcp::stream& socket, std::string_view first, std::string_view second)
{
    for (;;)
    {
#ifdef _WIN32
        // Winsock takes a non-blocking send of any size whole while the send buffer has room, and buffers all of
        // it: a response sent in one call would be accepted at once, whatever the peer reads, and never be seen to
        // stall. One step at a time leaves the rest to wait for the peer, and each step the socket takes is
        // progress.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): filled below.
        std::array<WSABUF, 2> buffers;
        DWORD parts = 0;
        auto room = send_stall::step;
        for (const auto part : {first, second})
        {
            if (const auto size = std::min(part.size(), room); size != 0)
            {
                // Socket send APIs borrow read-only storage.
                buffers[parts++] = {static_cast<ULONG>(size), const_cast<char*>(part.data())};
                room -= size;
            }
        }
        DWORD sent = 0;
        if (::WSASend(socket.native_handle(), buffers.data(), parts, &sent, 0, nullptr, nullptr) == 0)
        {
            return sent;
        }
        const auto error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK)
        {
            return 0;
        }
        if (error != WSAEINTR)
        {
            throw std::system_error(error, std::system_category(), "HTTP/1 TCP write");
        }
#else
#if defined(MSG_NOSIGNAL)
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto count = [&]
        {
            if (first.empty() || second.empty())
            {
                const auto bytes = first.empty() ? second : first;
                return ::send(socket.native_handle(), bytes.data(), bytes.size(), flags);
            }
            // Socket send APIs borrow read-only storage.
            std::array<iovec, 2> buffers{
                iovec{const_cast<char*>(first.data()), first.size()},
                iovec{const_cast<char*>(second.data()), second.size()}
            };
            msghdr message{};
            message.msg_iov = buffers.data();
            message.msg_iovlen = buffers.size();
            return ::sendmsg(socket.native_handle(), &message, flags);
        }();
        if (count >= 0)
        {
            return static_cast<std::size_t>(count);
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            return 0;
        }
        if (errno != EINTR)
        {
            throw std::system_error(errno, std::generic_category(), "HTTP/1 TCP write");
        }
#endif
    }
}

// Bound the syscall itself: a writable TCP socket can accept several MiB in one send.
struct tcp_write
{
    std::string_view head;
    std::string_view body;
    std::size_t* progress = nullptr;
    std::size_t budget = tcp_quantum;

    bool empty() const noexcept
    {
        return head.empty() && body.empty();
    }

    bool advance(tcp::stream& stream)
    {
        if (auto error = net::socket_state(stream.context(), stream.native_handle()))
        {
            throw std::system_error(error.code(), "HTTP/1 TCP write");
        }
        const auto first = head.substr(0, budget);
        const auto second = body.substr(0, budget - first.size());
        const auto sent = profiling::measure(profiling::stage::send, [&] { return send_now(stream, first, second); });
        if (progress)
        {
            *progress += sent;
        }
        const auto leading = std::min(sent, head.size());
        head.remove_prefix(leading);
        body.remove_prefix(sent - leading);
        budget -= sent;
        return sent != 0;
    }
};

// Only a partial or blocked write needs a coroutine and a place on the stall ticker.
task<void> resume_tcp(tcp::stream& stream, tcp_write pending, bool blocked, send_stall& stall)
{
    while (!pending.empty())
    {
        if (blocked)
        {
            if (auto reason = co_await net::socket_wait{stream.context(), stream.native_handle(), true})
            {
                throw std::system_error(reason.code(), "HTTP/1 TCP write");
            }
            pending.budget = tcp_quantum;
        }
        else if (!pending.budget)
        {
            co_await stream.context().yield();
            pending.budget = tcp_quantum;
        }
        blocked = !pending.advance(stream);
        if (!blocked)
        {
            stall.progress();
        }
    }
}

// Other transports report no partial progress. Write one step at a time.
template <class Transport>
task<void> write_watched(Transport& stream, std::string_view head, std::string_view body, send_stall& stall)
{
    while (head.size() > send_stall::step)
    {
        co_await stream.write_all(pace::as_bytes(head.substr(0, send_stall::step)));
        head.remove_prefix(send_stall::step);
        stall.progress();
    }
    const auto first = send_stall::step - head.size();
    if (!head.empty() || !body.empty())
    {
        co_await write_parts(stream, head, body.substr(0, first));
    }
    body.remove_prefix(std::min(first, body.size()));
    while (!body.empty())
    {
        stall.progress();
        const auto part = body.substr(0, send_stall::step);
        co_await stream.write_all(pace::as_bytes(part));
        body.remove_prefix(part.size());
    }
}

template <class Transport>
std::optional<task<void>> start_write(
    Transport& stream,
    std::string_view head,
    std::string_view body,
    send_stall& stall,
    std::size_t* progress = nullptr
)
{
    const bool small = head.size() + body.size() <= send_stall::step;
    if constexpr (std::is_same_v<Transport, tcp::stream>)
    {
        // Keep small writes on the completion backend when available.
        if (!small || !socket_completion_access::enabled(stream.context(), false))
        {
            tcp_write pending{head, body, progress};
            if (pending.empty())
            {
                return std::nullopt;
            }
            const bool blocked = !pending.advance(stream);
            if (pending.empty())
            {
                return std::nullopt;
            }
            stall.begin();
            return resume_tcp(stream, pending, blocked, stall);
        }
    }
    else if (!small)
    {
        stall.begin();
        return write_watched(stream, head, body, stall);
    }
    stall.begin();
    return write_parts(stream, head, body, progress);
}

void validate_options(const server_options& options)
{
    for (const auto& timeout : {options.header_timeout, options.request_timeout, options.send_timeout})
    {
        if (timeout && timeout->count() <= 0)
        {
            throw std::invalid_argument("HTTP server timeouts must be positive");
        }
    }
}

template <class Transport>
task<bool> write_response(
    Transport& stream,
    response& outgoing,
    bool& keep_alive,
    bool head_request,
    bool http10,
    send_stall& stall,
    forwarded_head* forwarded = nullptr,
    http::detail::delivery_state* observed = nullptr,
    [[maybe_unused]] socket_deadline* socket_wait = nullptr
)
{
    response_buffer encoded;
    std::string_view body;
    try
    {
        body = encode_response(
            encoded.bytes,
            outgoing,
            keep_alive,
            head_request,
            http10,
            forwarded ? forwarded->inline_length() : std::nullopt,
            false,
            gather_response<Transport>,
            // A forwarded response keeps the Date of its origin.
            !forwarded || !forwarded->accepted || !forwarded->dated
        );
    }
    catch (const std::invalid_argument&)
    {
        keep_alive = false;
        if (forwarded)
        {
            forwarded->accepted = false;
        }
        outgoing = response{.status = 500, .body = "Internal Server Error\n"};
        body = encode_response(
            encoded.bytes,
            outgoing,
            false,
            head_request,
            http10,
            {},
            false,
            gather_response<Transport>
        );
    }
    auto head = forwarded ? forwarded->finish(encoded.bytes) : std::string_view(encoded.bytes);
    std::size_t* progress = nullptr;
    if (forwarded && forwarded->observation)
    {
        const auto inlined = forwarded->inline_length().value_or(0);
        forwarded->observation->outcome.status = outgoing.status;
        progress = forwarded->observation->segment(head.size() - inlined, body.size() + inlined);
        if (forwarded->delivery)
        {
            forwarded->delivery->head_size = head.size() - inlined;
        }
    }
    else if (observed)
    {
        observed->direct_http1 = false;
        observed->outcome.status = outgoing.status;
        const auto payload = head_request || outgoing.status == 204 || outgoing.status == 205 || outgoing.status == 304
                                 ? 0
                                 : outgoing.body_view().size();
        if constexpr (gather_body<Transport>)
        {
            observed->counted_tcp = true;
            const bool chunked = outgoing.chunked && !http10 && payload;
            observed->head_size = chunked ? head.find("\r\n\r\n") + 4 : head.size();
            const auto prefix = chunked ? head.find("\r\n", observed->head_size) + 2 : head.size();
            progress = observed->segment(prefix, payload);
        }
        else
        {
            observed->in_write = true;
            observed->bytes = head.size() + body.size();
            observed->payload = payload;
        }
    }
#ifdef PACE_HAS_TLS
    if constexpr (std::is_base_of_v<tls::stream, Transport>)
    {
        // Let the other ready connections consume input before sealing and sending this response.
        co_await stream.context().yield();
    }
#endif
    try
    {
        if constexpr (gather_body<Transport>)
        {
            // Coalesce after accounting so a partial write still counts only
            // actual payload bytes. Never grow the buffer for this copy.
            if (!forwarded && !body.empty() && body.size() <= response_prefix::inline_limit
                && body.size() <= encoded.bytes.capacity() - encoded.bytes.size())
            {
                encoded.bytes.append(body);
                head = encoded.bytes;
                body = {};
            }
        }
#if defined(__linux__)
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            // A tracked or gathered write uses the normal writer's byte
            // accounting. A short inline completion resumes at its exact suffix.
            if (!forwarded && !progress && body.empty() && !head.empty() && head.size() <= send_stall::step
                && socket_completion_access::enabled(stream.context(), false))
            {
                stall.begin();
                tcp::gather_write::single_send sending(stream);
                const auto completion = co_await sending.post(pace::as_bytes(head));
                const auto sent = sending.sent(completion);
                head.remove_prefix(sent);
                if (sent && !head.empty())
                {
                    stall.progress();
                }
            }
        }
#endif
#ifdef PACE_HAS_TLS
        if constexpr (std::is_base_of_v<tls::stream, Transport>)
        {
            // The yield above still observes cancellation queued by the
            // handler. Only borrow the session watch for the socket write.
            // Larger replies retain per-step progress and timeout checks.
            if (socket_wait && !forwarded && !observed && head.size() + body.size() <= send_stall::step)
            {
                if (auto* socket = tls::detail::driver::tcp_transport(stream))
                {
                    stall.begin();
                    co_await socket_wait->run(*socket, tls::detail::driver::write_borrowed(stream, head, body));
                    head = {};
                    body = {};
                }
            }
        }
#endif
        if (!head.empty() || !body.empty())
        {
            if (auto write = start_write(stream, head, body, stall, progress))
            {
                co_await std::move(*write);
            }
        }
    }
    catch (const std::system_error&)
    {
        stall.end();
        throw;
    }
    if (observed)
    {
        observed->in_write = false;
        observed->sent_head();
        observed->finish(false);
    }
    http::response_body_buffer::release(outgoing.body);
    stall.end();
    co_return true;
}

bool early_method(std::string_view method) noexcept
{
    return method == "GET" || method == "HEAD" || method == "OPTIONS";
}

#ifdef PACE_HAS_TLS
// All early bytes seed the parser before its first transport read. Once it needs more bytes,
// any subsequent request in the pending buffer starts in authenticated application data.
struct http1_tls_stream : tls::stream
{
    explicit http1_tls_stream(tls::stream transport)
        : stream(std::move(transport))
    {
    }

    bool read_application = false;

    task<std::span<const std::byte>> read_view(std::size_t limit)
    {
        read_application = true;
        return tls::detail::driver::read_view(*this, limit);
    }

    // A body read can also mark the end of the early-data prefix.
    // NOLINTNEXTLINE(bugprone-derived-method-shadowing-base-method)
    task<std::size_t> read_some(std::span<std::byte> destination)
    {
        read_application = true;
        return stream::read_some(destination);
    }
};
#endif

template <class Transport>
task<void> discard_after_response(Transport& stream)
{
    constexpr auto grace = std::chrono::milliseconds{100};
    const auto end = std::chrono::steady_clock::now() + grace;
    phase_deadline deadline(stream, grace);
    co_await stream.shutdown_write();
    std::array<std::byte, 4096> discarded{};
    for (std::size_t total = 0; total < std::size_t{64} * 1024;)
    {
        deadline.check();
        std::size_t count = 0;
        try
        {
            count = co_await stream.read_some(discarded);
        }
        catch (const std::system_error&)
        {
            // The grace period closed the connection: a client that keeps it open past the answer ends it normally.
            if (deadline.expired())
            {
                co_return;
            }
            throw;
        }
        if (!count)
        {
            co_return;
        }
        total += count;
    }
    // A fast uploader can exhaust the discard budget before reading the reply.
    // Leave the write side half-closed for the rest of the grace period.
    co_await stream.context().sleep_for(end - std::chrono::steady_clock::now());
}

// The response that ends the connection has been written: a peer that resets the connection or stays silent while
// it closes ends it normally. Only cancellation propagates.
template <class Transport>
task<void> close_after_response(Transport& stream, bool unread_body)
{
    try
    {
        if (unread_body)
        {
            co_await discard_after_response(stream);
        }
        else
        {
            co_await stream.close_gracefully();
        }
    }
    catch (const std::system_error& error)
    {
        if (error.code() == std::errc::operation_canceled)
        {
            throw;
        }
        stream.close();
    }
}

inline constexpr std::string_view continue_response = "HTTP/1.1 100 Continue\r\n\r\n";

// Pull at most one transport read per call, including when a peer pauses mid-chunk.
template <class Transport>
struct body_cursor
{
    Transport& stream;
    std::string& pending;
    const framing& frame;
    limits bounds;
    phase_deadline& deadline;
    std::size_t remaining = 0, total = 0, chunks = 0;
    std::size_t window = 16384, max_window = 65536;
    // Set while the request expects 100 Continue and no response has started: the first read that needs the
    // transport announces it.
    const bool* announce = nullptr;
    bool eof = false, read_cancelled = false, close_delimited = false;
    bool probe_after_handoff = false;
    std::uint64_t* received = nullptr;
    header_map trailers{};
    std::exception_ptr failure{};

    bool finished() const noexcept
    {
        return eof || (!close_delimited && !frame.chunked && !remaining);
    }

    task<std::string> read()
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        if (finished())
        {
            co_return std::string{};
        }
        try
        {
            deadline.resume();
            if (const auto* responding = std::exchange(announce, nullptr);
                responding && !*responding && pending.empty())
            {
                co_await stream.write_all(pace::as_bytes(continue_response));
            }
            auto data = co_await next_chunk();
            deadline.check();
            deadline.pause();
            co_return data;
        }
        catch (const std::system_error& error)
        {
            deadline.pause();
            read_cancelled = error.code() == std::errc::operation_canceled;
            failure = std::current_exception();
            throw;
        }
        catch (...)
        {
            deadline.pause();
            failure = std::current_exception();
            throw;
        }
    }

    task<std::string> next_chunk()
    {
        if (eof)
        {
            co_return std::string{};
        }
        if (close_delimited)
        {
            std::string bytes;
            if (pending.empty())
            {
                bytes.resize(16384);
                bytes.resize(co_await stream.read_some(pace::as_writable_bytes(bytes)));
                eof = bytes.empty();
            }
            else
            {
                bytes = pending.substr(0, 16384);
                pending.erase(0, bytes.size());
            }
            if (bounds.max_streamed_body_bytes)
            {
                if (bytes.size() > *bounds.max_streamed_body_bytes - total)
                {
                    throw parse_failure{413};
                }
                total += bytes.size();
            }
            co_return bytes;
        }
        if (!remaining && frame.chunked)
        {
            if (chunks)
            {
                if (pending.size() < 2)
                {
                    co_await fill_chunk_terminator(stream, pending);
                }
                if (!pending.starts_with("\r\n"))
                {
                    throw parse_failure{400};
                }
                pending.erase(0, 2);
            }
            if (chunks >= bounds.max_chunks)
            {
                throw parse_failure{413};
            }
            ++chunks;
            remaining = chunk_size(co_await read_line(stream, pending, bounds.max_chunk_line_bytes));
            if (bounds.max_streamed_body_bytes)
            {
                if (remaining > *bounds.max_streamed_body_bytes - total)
                {
                    throw parse_failure{413};
                }
                total += remaining;
            }
            if (!remaining)
            {
                co_await read_trailers(stream, pending, frame, bounds, trailers);
            }
        }
        if (!remaining)
        {
            eof = true;
            co_return std::string{};
        }
        const auto wanted = std::min(remaining, window);
        std::string bytes;
        if (pending.empty())
        {
            bytes.resize(wanted);
            if constexpr (std::is_same_v<Transport, tcp::stream>)
            {
                if (probe_after_handoff && remaining < frame.length.value_or(0))
                {
                    tcp::read_hint::after_handoff(stream);
                }
            }
            const auto count = co_await stream.read_some(pace::as_writable_bytes(bytes));
            if (!count)
            {
                throw parse_failure{400};
            }
            bytes.resize(count);
            if constexpr (std::is_same_v<Transport, tcp::stream>)
            {
                // Grow only after a full read of a long fixed-length body. Never
                // wait for a full window or read into a pipelined request.
                if (!frame.chunked && count == window && remaining - count >= max_window)
                {
                    window = max_window;
                }
                else if (count < 16384)
                {
                    window = 16384;
                }
            }
        }
        else if (
            pending.size() == remaining && remaining <= wanted && pending.capacity() <= max_coalesced_response_body
        )
        {
            // No pipelined bytes follow this chunk. Transfer the small buffer
            // directly to the reader rather than copying it into a second string.
            bytes.swap(pending);
        }
        else
        {
            bytes = pending.substr(0, wanted);
            pending.erase(0, bytes.size());
        }
        remaining -= bytes.size();
        if (received)
        {
            *received += bytes.size();
        }
        co_return bytes;
    }
};

template <class Transport>
task<void> deliver_response(
    Transport& stream,
    std::string& pending,
    const received_head& head,
    framing& frame,
    limits bounds,
    response& result,
    client_flow& flow
)
{
    if (result.status == 205)
    {
        bounds.max_streamed_body_bytes = 0;
    }
    if (bounds.max_streamed_body_bytes && frame.length > bounds.max_streamed_body_bytes)
    {
        throw parse_failure{413};
    }
    phase_deadline deadline;
    body_cursor<Transport> cursor{stream, pending, frame, bounds, deadline, frame.length.value_or(0)};
    cursor.close_delimited = !frame.length && !frame.chunked;
    if (cursor.close_delimited)
    {
        result.close = true;
    }
    auto reader = http::detail::body_access::reader([&] { return cursor.read(); }, cursor.trailers);
    if constexpr (std::is_same_v<Transport, tcp::stream>)
    {
        // Only a plain fixed-length origin has neither trailers nor a borrowed
        // TLS record. Keep read-ahead in the head window until its write returns.
        auto* source = flow.gateway;
        if (source && source->window >= cursor.window && frame.length && !frame.chunked)
        {
            cursor.probe_after_handoff = stream.context().backend() == io_backend::epoll;
            if (cursor.remaining >= source->window && source->window <= gateway_capacity)
            {
                source->stream = &stream;
                source->remaining = cursor.remaining;
                source->prefix = head.bytes.substr(head.size, cursor.remaining);
                source->probe = cursor.probe_after_handoff;
                const auto ahead = source->prefix.size();
                co_await flow.body.receive(result, reader);
                if (source->storage)
                {
                    gateway_spare(source->window) = std::move(source->storage);
                }
                source->stream = nullptr;
                head.consume(pending, ahead);
                flow.complete = !source->remaining;
                co_return;
            }
        }
    }
    head.consume(pending);
    co_await flow.body.receive(result, reader);
    if (cursor.failure)
    {
        std::rethrow_exception(cursor.failure);
    }
    flow.complete = cursor.finished();
    result.trailers = std::move(cursor.trailers);
}

std::string encode_switch(const response& head, bool connect)
{
    const bool upgrade = head.status == 101;
    if ((upgrade && connect) || (!upgrade && (!connect || head.status < 200 || head.status >= 300))
        || !head.body_view().empty() || !head.trailers.empty() || head.chunked)
    {
        throw std::invalid_argument("invalid HTTP tunnel response");
    }
    std::string encoded =
        "HTTP/1.1 " + std::to_string(head.status)
        + (upgrade ? " Switching Protocols\r\nConnection: Upgrade\r\n" : " Connection Established\r\n");
    for (const auto& field : head.headers)
    {
        validate_output_field(field);
        if (managed_field(field.name))
        {
            throw std::invalid_argument("invalid HTTP tunnel response field");
        }
        encoded.append(field.name).append(": ").append(field.value).append("\r\n");
    }
    if (upgrade && head.header("Upgrade").empty())
    {
        throw std::invalid_argument("HTTP 101 requires an Upgrade field");
    }
    encoded.append("\r\n");
    return encoded;
}

template <class Transport>
task<void> write_informational(Transport& stream, const response& metadata, std::size_t& informational, bool http10)
{
    if (informational >= 8 || metadata.status < 100 || metadata.status >= 200 || metadata.status == 101
        || !metadata.body_view().empty() || !metadata.trailers.empty())
    {
        throw std::invalid_argument("invalid HTTP/1 informational response");
    }
    ++informational;
    if (http10)
    {
        co_return;
    }
    std::string encoded = "HTTP/1.1 " + std::to_string(metadata.status) + " ";
    encoded.append(reason(metadata.status)).append("\r\n");
    for (const auto& field : metadata.headers)
    {
        validate_output_field(field);
        if (managed_field(field.name))
        {
            throw std::invalid_argument("invalid HTTP/1 informational framing field");
        }
        encoded.append(field.name).append(": ").append(field.value).append("\r\n");
    }
    encoded += "\r\n";
    co_await stream.write_all(pace::as_bytes(encoded));
}

template <class Transport>
task<bool> serve_stream(
    Transport& stream,
    std::string& pending,
    parsed_request& incoming,
    const http::detail::streaming_function& handle,
    limits bounds,
    std::optional<std::size_t> admitted_body_limit,
    bool keep_alive,
    bool& committed,
    phase_deadline& read_deadline,
    send_stall& stall,
    const drain_signal* drain,
    http::detail::delivery_state* observed
)
{
    auto input_bounds = bounds;
    if (admitted_body_limit)
    {
        input_bounds.max_body_bytes = *admitted_body_limit;
        input_bounds.max_streamed_body_bytes =
            std::min(*admitted_body_limit, bounds.max_streamed_body_bytes.value_or(SIZE_MAX));
    }
    const auto length = incoming.frame.length.value_or(0);
    if (input_bounds.max_streamed_body_bytes && length > *input_bounds.max_streamed_body_bytes)
    {
        throw parse_failure{413};
    }
    read_deadline.pause();
    body_cursor<Transport> cursor{stream, pending, incoming.frame, input_bounds, read_deadline, length};
    if (observed)
    {
        cursor.received = &observed->received;
    }
    if (incoming.frame.expect_continue)
    {
        cursor.announce = &committed;
    }
    bool body_read = false;
    bool taken = false;
    std::optional<raw_connection<Transport>> raw;
    auto reader = http::detail::body_access::reader(
        [&]
        {
            if (taken)
            {
                throw std::logic_error("HTTP transport taken over");
            }
            body_read = true;
            return cursor.read();
        },
        cursor.trailers,
        [&]
        {
            if (cursor.read_cancelled)
            {
                cursor.failure = {};
            }
            keep_alive = keep_alive && cursor.finished();
        },
        input_bounds.max_body_bytes
    );
    const bool head = incoming.message.method == "HEAD";
    const bool connect = incoming.message.method == "CONNECT";
    const bool upgrade = !incoming.message.header("Upgrade").empty()
                         && std::ranges::any_of(
                             incoming.frame.connection_fields,
                             [](const auto& field) { return iequals(field, "upgrade"); }
                         );
    const bool http10 = incoming.message.version == "HTTP/1.0";
    std::optional<std::size_t> remaining;
    bool fixed_length = false;
    bool suppress = false;
    bool chunked = false;
    bool finished = false;
    bool writing = false;
    std::size_t informational = 0;
    header_map trailers;
    auto start = [&](response metadata, std::optional<std::size_t> bytes, bool buffered) -> task<void>
    {
        if (committed)
        {
            throw std::logic_error("streamed response already started");
        }
        if (bounds.max_streamed_body_bytes && bytes > bounds.max_streamed_body_bytes)
        {
            throw std::invalid_argument("streamed response body limit");
        }
        const bool rejects_input = metadata.status >= 400 && !cursor.finished();
        keep_alive = keep_alive && !metadata.close && !rejects_input && (bytes || !http10)
                     && !(drain && drain->requested()) && !incoming.frame.upgrade;
        chunked = !bytes && !http10;
        if (buffered && !metadata.body.empty())
        {
            // Splitting an owned payload must not uncover a stale shared fallback.
            metadata.shared_body.reset();
        }
        auto body = buffered && !gather_response<Transport> ? take_large_response_body(metadata.body) : std::string{};
        const auto encoded_length = buffered && body.empty() ? std::nullopt : bytes;
        response_buffer encoded;
        auto tail = encode_response(
            encoded.bytes,
            metadata,
            keep_alive,
            head,
            http10,
            encoded_length,
            !bytes,
            gather_response<Transport>
        );
        fixed_length = bytes.has_value();
        remaining = bytes ? bytes : bounds.max_streamed_body_bytes;
        suppress = head || metadata.status == 204 || metadata.status == 205 || metadata.status == 304;
        committed = true;
        if (observed)
        {
            observed->outcome.status = metadata.status;
            observed->in_write = true;
        }
        net::pending_operation guard(writing, "another HTTP response write is pending");
        try
        {
            if (auto write = start_write(stream, encoded.bytes, tail, stall))
            {
                co_await std::move(*write);
            }
            if (observed)
            {
                observed->sent_head();
                observed->accepted(
                    encoded.bytes.size() + tail.size(),
                    buffered && !suppress ? metadata.body_view().size() : 0
                );
            }
            if (!suppress && !body.empty())
            {
                if (observed)
                {
                    observed->in_write = true;
                }
                stall.progress();
                if (auto write = start_write(stream, body, {}, stall))
                {
                    co_await std::move(*write);
                }
                if (observed)
                {
                    observed->accepted(body.size(), body.size());
                }
            }
        }
        catch (...)
        {
            stream.close();
            stall.end();
            throw;
        }
        stall.end();
        if (buffered)
        {
            remaining = 0;
        }
    };
    // Takes the connection over, after sending `metadata` if any. An owned tunnel moves the transport and the
    // buffered bytes out of the server, which then returns without touching the moved-from transport again.
    auto claim = [&](std::optional<response> metadata, bool owned) -> task<tunnel>
    {
        if (committed || (!metadata && body_read) || (metadata && (!cursor.finished() || (!connect && !upgrade))))
        {
            throw std::logic_error("HTTP transport cannot be taken over");
        }
        if (metadata)
        {
            const auto encoded = encode_switch(*metadata, connect);
            committed = true;
            if (observed)
            {
                observed->outcome.status = metadata->status;
                observed->in_write = true;
            }
            stall.begin();
            try
            {
                co_await pace::write(stream, encoded);
            }
            catch (const std::system_error&)
            {
                stall.end();
                throw;
            }
            stall.end();
            if (observed)
            {
                observed->sent_head();
                observed->accepted(encoded.size(), 0);
            }
        }
        if (observed)
        {
            observed->tunnel = true;
            if (!metadata)
            {
                observed->unframed = true;
            }
        }
        committed = true;
        taken = true;
        if (owned)
        {
            co_return tunnel::own(owned_connection<Transport>(std::move(stream), std::exchange(pending, {})));
        }
        raw.emplace(stream, pending);
        co_return tunnel::borrow(*raw);
    };
    auto writer = http::detail::body_access::writer(
        buffered_response_start{start},
        [&](std::string_view bytes) -> task<void>
        {
            net::pending_operation guard(writing, "another HTTP response write is pending");
            if (!committed || taken || finished || (remaining && bytes.size() > *remaining))
            {
                throw std::logic_error("invalid streamed response length");
            }
            if (remaining)
            {
                *remaining -= bytes.size();
            }
            if (suppress)
            {
                co_return;
            }
            if (chunked)
            {
                stall.begin();
            }
            try
            {
                if (chunked)
                {
                    while (!bytes.empty())
                    {
                        const auto n = std::min<std::size_t>(bytes.size(), 16384);
                        std::string framed;
                        append_chunk(framed, bytes.substr(0, n));
                        if (observed)
                        {
                            observed->in_write = true;
                        }
                        co_await stream.write_all(pace::as_bytes(framed));
                        if (observed)
                        {
                            observed->accepted(framed.size(), n);
                        }
                        bytes.remove_prefix(n);
                        stall.progress();
                    }
                }
                else
                {
                    if (observed)
                    {
                        observed->in_write = true;
                    }
                    if (auto write = start_write(stream, bytes, {}, stall))
                    {
                        co_await std::move(*write);
                    }
                    if (observed)
                    {
                        observed->accepted(bytes.size(), bytes.size());
                    }
                }
            }
            catch (const std::system_error&)
            {
                stall.end();
                throw;
            }
            stall.end();
        },
        [&claim](std::optional<response> metadata, http::tunnel_ownership ownership)
        { return claim(std::move(metadata), ownership == http::tunnel_ownership::owned); },
        [&](header_map fields) -> task<void>
        {
            if (!committed || taken || std::exchange(finished, true))
            {
                throw std::logic_error("invalid streamed response completion");
            }
            if (chunked && !suppress)
            {
                (void)trailer_declaration(fields);
                trailers = std::move(fields);
            }
            co_return;
        },
        [&](const response& metadata) -> task<void>
        {
            if (committed)
            {
                throw std::invalid_argument("informational response after final head");
            }
            return write_informational(stream, metadata, informational, http10);
        }
    );
    co_await handle(std::move(incoming.message), reader, writer);
    if (taken)
    {
        if (observed)
        {
            observed->finish(false);
        }
        co_return false;
    }
    // A handler may have swallowed the failure of a write that the send timeout ended.
    stall.check();
    if (!stream.is_open())
    {
        co_return false;
    }
    if (cursor.failure)
    {
        std::rethrow_exception(cursor.failure);
    }
    if (!committed || (!suppress && fixed_length && remaining.value_or(0)))
    {
        throw std::logic_error("incomplete streamed response");
    }
    if (chunked && !suppress)
    {
        auto end = encode_chunks({}, trailers);
        stall.begin();
        try
        {
            if (observed)
            {
                observed->in_write = true;
            }
            co_await stream.write_all(pace::as_bytes(end));
            if (observed)
            {
                observed->accepted(end.size(), 0);
            }
        }
        catch (const std::system_error&)
        {
            stall.end();
            throw;
        }
        stall.end();
    }
    if (observed)
    {
        observed->finish(false);
    }
    if (!keep_alive || !cursor.finished())
    {
        co_await close_after_response(stream, !cursor.finished());
        co_return false;
    }
    co_return true;
}

// Both sockets belong to the same connection coroutine. Keep exactly one read or write outstanding and
// let cancellation and the idle timer follow that socket, including while a slow client has stopped reading.
struct response_relay
{
    tcp::stream& client;
    forwarded_head& fields;
    socket_deadline& io;
    send_stall& stall;
    const drain_signal* drain;
    bool& keep_alive;
    bool& committed;

    task<void> send(tcp::stream& origin, const response& reply, std::string& pending, std::size_t length) const
    {
        const auto end = fields.lifetime ? deadline::after(*fields.lifetime) : deadline{};
        const auto expires = [&] { return fields.idle ? earlier(end, deadline::after(*fields.idle)) : end; };
        keep_alive = keep_alive && !(drain && drain->requested());
        response_buffer encoded;
        encode_response(encoded.bytes, reply, keep_alive, false, false, length, false, false, !fields.dated);
        const auto prefix = std::min(pending.size(), length);
        std::string_view chunk = std::string_view(pending).substr(0, prefix);
        const auto window = std::min(length - prefix, fields.relay_window);
        auto storage = window ? std::make_unique_for_overwrite<char[]>(window) : nullptr;
        std::size_t served = 0;
        // The setup deadline can still expire here. Keep the upstream fields private until it has passed.
        io.watch(client, expires());
        fields.accepted = true;
        auto head = fields.finish(encoded.bytes);
        committed = true;
        fields.relaying = true;
        std::size_t* progress = nullptr;
        if (fields.observation)
        {
            fields.observation->outcome.status = reply.status;
            progress = fields.observation->segment(head.size(), length);
            if (fields.delivery)
            {
                fields.delivery->head_size = head.size();
            }
        }
        for (;;)
        {
            fields.writing_downstream = true;
            try
            {
                if (auto write = start_write(client, head, chunk, stall, progress))
                {
                    co_await std::move(*write);
                }
            }
            catch (...)
            {
                stall.end();
                throw;
            }
            stall.end();
            io.watch(origin, expires());
            fields.writing_downstream = false;
            length -= chunk.size();
            served += chunk.size();
            if (!head.empty())
            {
                if (fields.delivery)
                {
                    fields.delivery->sent_head();
                }
                pending.erase(0, prefix);
                head = {};
            }
            if (!length)
            {
                io.watch(origin, {});
                co_return;
            }
            if (served >= tcp_quantum)
            {
                co_await origin.context().yield();
                served = 0;
            }
            // Include the initial prefix and any short reads in this turn's
            // byte budget. A larger window must not defer another ready writer.
            const auto bytes = std::span(storage.get(), std::min({length, window, tcp_quantum - served}));
            const auto count = co_await origin.read_some(pace::as_writable_bytes(bytes));
            if (!count)
            {
                throw parse_failure{400};
            }
            chunk = {storage.get(), count};
            io.watch(client, expires());
        }
    }
};

template <class Transport>
task<bool> forward_bodyless(
    Transport& stream,
    const http::proxy_route& route,
    parsed_request& incoming,
    response& reply,
    bool keep_alive,
    send_stall& stall,
    const drain_signal* drain,
    bool& committed,
    socket_deadline& socket_wait,
    std::string& head_storage,
    http::detail::delivery_state* report
)
{
    auto& message = incoming.message;
    const bool head = message.method == "HEAD";
    std::size_t informational = 0;
    const response_head_handler inform = [&](const response& metadata)
    { return write_informational(stream, metadata, informational, false); };
    forwarded_head outgoing_head(head_storage);
    if (report)
    {
        report->direct_http1 = true;
        outgoing_head.observation = message.observation;
        outgoing_head.delivery = report;
    }
    const http::proxy_request_fields
        fields{incoming.frame.connection_fields, incoming.frame.close_named, inform, socket_wait, outgoing_head};
    if constexpr (std::is_same_v<Transport, tcp::stream>)
    {
        response_relay relay{stream, outgoing_head, socket_wait, stall, drain, keep_alive, committed};
        outgoing_head.relay =
            [&relay](tcp::stream& origin, const response& metadata, std::string& pending, std::size_t size)
        { return relay.send(origin, metadata, pending, size); };
        try
        {
            co_await route.forward(message, reply, fields);
        }
        catch (...)
        {
            if (committed)
            {
                co_return false;
            }
            throw;
        }
        if (committed)
        {
            outgoing_head.finish_observation(false);
            if (!keep_alive || (drain && drain->requested()))
            {
                co_await close_after_response(stream, false);
                co_return false;
            }
            co_return true;
        }
    }
    else
    {
        co_await route.forward(message, reply, fields);
    }
    keep_alive = keep_alive && !reply.close && !(drain && drain->requested());
    committed = true;
    if (reply.trailers.empty())
    {
        reply.chunked = false;
        auto writing = write_response(stream, reply, keep_alive, head, false, stall, &outgoing_head);
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            co_await socket_wait.run(stream, std::move(writing));
        }
        else
        {
            co_await std::move(writing);
        }
    }
    else
    {
        // The upstream body is already bounded. Keep transient chunk framing bounded too.
        auto body = reply.take_body();
        auto trailers = std::exchange(reply.trailers, {});
        reply.chunked = false;
        response_buffer encoded;
        encode_response(
            encoded.bytes,
            reply,
            keep_alive,
            head,
            false,
            {},
            true,
            false,
            !outgoing_head.accepted || !outgoing_head.dated
        );
        stall.begin();
        try
        {
            const auto wire = outgoing_head.finish(encoded.bytes);
            auto* observed = outgoing_head.observation.get();
            if (observed)
            {
                observed->outcome.status = reply.status;
            }
            co_await write_parts(stream, wire, {}, observed ? observed->segment(wire.size(), 0) : nullptr);
            if (report)
            {
                report->sent_head();
            }
            if (!head && reply.status != 204 && reply.status != 205 && reply.status != 304)
            {
                std::string_view remaining = body;
                while (!remaining.empty())
                {
                    stall.progress();
                    const auto chunk = remaining.substr(0, 16384);
                    encoded.bytes.clear();
                    append_chunk(encoded.bytes, chunk);
                    const auto prefix = encoded.bytes.size() - chunk.size() - 2;
                    co_await write_parts(
                        stream,
                        encoded.bytes,
                        {},
                        observed ? observed->segment(prefix, chunk.size()) : nullptr
                    );
                    remaining.remove_prefix(chunk.size());
                }
                (void)trailer_declaration(trailers);
                auto end = encode_chunks({}, trailers);
                co_await write_parts(stream, end, {}, observed ? observed->segment(end.size(), 0) : nullptr);
            }
        }
        catch (const std::system_error&)
        {
            stall.end();
            throw;
        }
        stall.end();
    }
    outgoing_head.finish_observation(false);
    if (!keep_alive)
    {
        co_await close_after_response(stream, false);
    }
    co_return keep_alive;
}

// Batch only adjacent, already buffered requests. Never read or wait for a
// handler to fill a batch. The wire bytes belong to this connection until sent.
struct response_batch
{
    static constexpr std::size_t max_count = 16;
    static constexpr std::size_t max_bytes = 4096;
    std::unique_ptr<std::byte[]> bytes = std::make_unique_for_overwrite<std::byte[]>(request_window::burst);
    std::uint32_t capacity{request_window::burst};
    std::size_t size{};
    std::size_t count{};
    std::conditional_t<http::detail::cache_request_fields, batch_fields, pipeline_routes> previous;

    static std::unique_ptr<response_batch> acquire();
    static void recycle(std::unique_ptr<response_batch> sent) noexcept;

    // After input.compact() the receive no longer has any readers. Exchange
    // the two buffers so another connection can reuse the batch storage
    // immediately, while the session owns the entire wire through short writes.
    static std::string_view prepare_send(std::unique_ptr<response_batch>& batch, request_window& window) noexcept
    {
        const auto wire = as_string_view({batch->bytes.get(), batch->size});
        if (window.capacity == request_window::burst && batch->size <= request_window::burst)
        {
            window.bytes.swap(batch->bytes);
            std::swap(window.capacity, batch->capacity);
            recycle(std::move(batch));
        }
        return wire;
    }

    static void finish_send(std::unique_ptr<response_batch>& batch, request_window& window) noexcept
    {
        if (batch)
        {
            recycle(std::move(batch));
        }
        else if (window.capacity > request_window::burst)
        {
            // A previous large batch may have grown the exchanged buffer.
            // Release it before this connection waits for another request.
            window.release_consumed();
        }
    }

    static bool next_ready(received_head& next, std::string_view input, std::size_t limit, response_batch* batch)
    {
        // Only the writes are coalesced. Parse, validate and run each handler
        // in wire order, flushing before a body read or an asynchronous call.
        const auto bounded = input.substr(0, limit);
        if (bounded.size() < 4)
        {
            return false;
        }
        auto* previous = batch ? batch->previous.cache() : nullptr;
        auto size = previous ? previous->match_next(bounded) : 0;
        if (!size)
        {
            const auto end = header_scan::find_fields_end(bounded);
            if (end == std::string_view::npos)
            {
                return false;
            }
            size = end + 4;
        }
        next = received_head{input, size, true};
        return true;
    }

    static bool append(std::unique_ptr<response_batch>& batch, response& reply, bool head_request)
    {
        if (reply.shared_body || reply.body.size() > 192 || reply.content_type.size() > 128 || reply.chunked
            || !reply.trailers.empty())
        {
            return false;
        }
        const auto store = [&](std::string_view body, std::string_view head)
        {
            const auto length = head.size() + body.size();
            if (length > max_bytes - (batch ? batch->size : 0))
            {
                return false;
            }
            if (!batch)
            {
                batch = acquire();
            }
            if (batch->size + length > batch->capacity)
            {
                auto grown = std::make_unique_for_overwrite<std::byte[]>(max_bytes);
                std::copy_n(batch->bytes.get(), batch->size, grown.get());
                batch->bytes = std::move(grown);
                batch->capacity = max_bytes;
            }
            auto* const payload = std::ranges::copy(pace::as_bytes(head), batch->bytes.get() + batch->size).out;
            std::ranges::copy(pace::as_bytes(body), payload);
            batch->size += length;
            ++batch->count;
            http::response_body_buffer::release(reply.body);
            return true;
        };

        if (reply.headers.empty())
        {
            // Only responses without custom fields may use the validated prefix.
            auto& last = response_prefix::local();
            if (!head_request && last.prepare(reply, true, reply.body.size()))
            {
                return store(reply.body, http::date_field::refresh_http1(last.wire, last.second));
            }
        }
        else
        {
            // Bound speculative encoding. The normal encoder below validates and
            // applies overrides, then store checks the exact complete wire size.
            auto room = max_bytes - (batch ? batch->size : 0);
            for (const auto& field : reply.headers)
            {
                if (room < 4 || field.name.size() > room - 4 || field.value.size() > room - 4 - field.name.size())
                {
                    return false;
                }
                room -= field.name.size() + field.value.size() + 4;
            }
        }
        response_buffer encoded;
        std::string_view body;
        try
        {
            body = encode_response(encoded.bytes, reply, true, head_request, false, {}, false, true);
        }
        catch (const std::invalid_argument&)
        {
            // The normal writer will replace this reply after sending the previous ones.
            return false;
        }
        return store(body, encoded.bytes);
    }
};

// Keep one batch per worker. Writes that cannot exchange buffers keep
// the whole batch until the transport has consumed it.
struct batch_spare final : pace::detail::idle_cache
{
    std::unique_ptr<response_batch> available;
    bool recent = false;
    using idle_cache::watch;

    batch_spare() noexcept
        : idle_cache(trim)
    {
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& spare = static_cast<batch_spare&>(entry);
        if (std::exchange(spare.recent, false) && spare.available)
        {
            return true;
        }
        spare.available.reset();
        return false;
    }
};

thread_local batch_spare spare_batch;

std::unique_ptr<response_batch> response_batch::acquire()
{
    if (spare_batch.available)
    {
        return std::move(spare_batch.available);
    }
    return std::make_unique<response_batch>();
}

void response_batch::recycle(std::unique_ptr<response_batch> sent) noexcept
{
    if (!spare_batch.available)
    {
        sent->previous.clear();
        sent->count = 0;
        sent->size = 0;
        spare_batch.available = std::move(sent);
        spare_batch.recent = true;
        spare_batch.watch();
    }
}

// Construct the synchronous result in the same slot a route miss can fill.
// The conversion calls the handler only after optional::emplace is ready.
struct handler_reply
{
    const http::detail::handler_base& chosen;
    request& message;

    explicit operator response() const
    {
        return chosen.call_sync(chosen, message);
    }
};

// All plain HTTP/1 roots in one listener group use the same handler,
// cancellation scope, observation hooks and send-stall ticker.
template <class Handler>
struct session_settings
{
    const Handler& handle;
    const server_options& options;
    drain_signal* drain = nullptr;
    socket_cancellations* shared = nullptr;
    cancellation_token cancellation{};
    std::shared_ptr<stall_ticker> ticker{};
    const http::detail::handler_base* reports = nullptr;
    // Owned by the listener's dispatch table for its entire lifetime.
    const handler* origin = nullptr;
    // The root owns a fixed stream capability. A live router advertises it
    // even when none of its current paths stream.
    const bool may_stream = [&]
    {
        if constexpr (std::is_same_v<Handler, handler>)
        {
            const auto* root = http::detail::handler_access::get(handle);
            return root && root->streams();
        }
        return false;
    }();
    // Both budgets begin at the same instant. Only the earlier one can fire while reading a head.
    const bool shorter_head =
        options.header_timeout && (!options.request_timeout || *options.header_timeout < *options.request_timeout);

    void initialize(io_context& io, cancellation_token parent)
    {
        cancellation = std::move(parent);
        ticker = send_stall::watch(io, options.send_timeout);
        if constexpr (std::is_same_v<Handler, handler>)
        {
            reports = http::detail::report_source(handle);
            if constexpr (!http::detail::cache_request_fields)
            {
                const auto* root = http::detail::handler_access::get(handle);
                origin = root ? root->origin_site() : nullptr;
            }
        }
    }
};

// Keep only the transport and in-flight state with an idle connection.
template <class Transport, class Handler>
struct server_session
{
    Transport& stream;
    const session_settings<Handler>& settings;
    std::string& pending;
    std::conditional_t<std::is_same_v<Transport, tcp::stream>, request_window, std::string> window{};
    std::unique_ptr<std::string> forwarded_fields{};
    std::optional<socket_deadline> socket_wait{};
    std::shared_ptr<const connection_info> connection{};
    phase_deadline deadline{};
    std::unique_ptr<response_batch> batch{};
    bool transferable = false;
    bool idle = false;
    bool drained = false;

    task<void> flush_batch(send_stall& stall, std::chrono::steady_clock::time_point request_start = {})
    {
        // The next request's body budget excludes waiting for earlier responses.
        const bool reading =
            request_start != std::chrono::steady_clock::time_point{} && settings.options.request_timeout;
        const auto before = reading ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (reading)
        {
            deadline.pause();
        }
        auto sending = std::move(batch);
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            try
            {
                if (auto write = start_write(stream, response_batch::prepare_send(sending, window), {}, stall))
                {
                    if (socket_wait)
                    {
                        co_await socket_wait->run(stream, std::move(*write));
                    }
                    else
                    {
                        co_await std::move(*write);
                    }
                }
            }
            catch (const std::system_error&)
            {
                settings.cancellation.throw_if_cancelled();
                stall.end();
                throw;
            }
        }
        stall.end();
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            response_batch::finish_send(sending, window);
        }
        if (reading)
        {
            const auto waited = std::chrono::steady_clock::now() - before;
            deadline.start(stream, settings.options.request_timeout, request_start + waited);
        }
        // MSVC needs a coroutine keyword even when the TCP-only awaits are discarded.
        co_return;
    }

    void note_error(unsigned error_status) const
    {
        if (settings.drain && settings.drain->counts && error_status != 500 && error_status != 501)
        {
            settings.drain->counts->http1_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }

    task<void> reject_head(unsigned status, bool head_request)
    {
        deadline.pause();
        note_error(status);
        send_stall stall(stream, settings.ticker.get(), settings.options.send_timeout);
        response outgoing{.status = status, .body = std::string(reason(status)) + "\n"};
        bool keep_alive = false;
        if (co_await write_response(stream, outgoing, keep_alive, head_request, false, stall))
        {
            co_await close_after_response(stream, false);
        }
    }

    PACE_ALWAYS_INLINE bool accept_head(
        received_head& received,
        parsed_request& incoming,
        request_input& input,
        std::size_t count,
        std::chrono::steady_clock::time_point now,
        bool& complete,
        batch_fields* previous,
        unsigned retained
    )
    {
        const auto& bounds = settings.options.bounds;
        complete = false;
        const bool current_version =
            parse_request_head(received, incoming, input, bounds, previous, retained, settings.origin != nullptr);
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            window.consumed(received, count == 0, incoming.frame.chunked || incoming.frame.length.value_or(0));
        }
        complete = true;
        deadline.check();
        // A buffered route with no body or admission hook has already
        // received every byte. There is no request phase left to arm.
        if (settings.shorter_head
            && (settings.options.admit || settings.may_stream || incoming.frame.chunked
                || incoming.frame.length.value_or(0)))
        {
            // Admission and body reads inherit the original request budget.
            deadline.start(stream, settings.options.request_timeout, now);
        }
        return current_version;
    }

    PACE_ALWAYS_INLINE void advance(
        const received_head& received,
        std::size_t& count,
        std::chrono::steady_clock::time_point& now,
        bool& head_request
    )
    {
        ++count;
        now = settings.options.request_timeout || settings.options.header_timeout
                  ? std::chrono::steady_clock::now()
                  : std::chrono::steady_clock::time_point{};
        deadline.start(
            stream,
            settings.shorter_head ? settings.options.header_timeout : settings.options.request_timeout,
            now
        );
        settings.cancellation.throw_if_cancelled();
        head_request = received.bytes.starts_with("HEAD ");
    }

    enum class batch_step
    {
        write,
        flush,
        restart,
        reuse,
        dispatch,
    };

    batch_step append_buffered(
        received_head& received,
        request_input& input,
        response& outgoing,
        bool head_request,
        request& message,
        bool read_only,
        unsigned repeated
    )
    {
        const bool more = response_batch::next_ready(
            received,
            input.remaining(),
            settings.options.bounds.max_header_bytes,
            batch.get()
        );
        if ((!more && !batch) || !response_batch::append(batch, outgoing, head_request))
        {
            return batch_step::write;
        }
        if (more && (batch->count >= 3 || (window.capacity && window.capacity <= idle_head_window))
            && stream.context().profile() != resource_profile::low_memory)
        {
            window.pipelined();
        }
        if (!more || batch->count == response_batch::max_count || batch->size == response_batch::max_bytes)
        {
            return batch_step::flush;
        }
        // Every body is read again, including the chunk framing.
        // Trailers and incomplete uploads flush the batch. Avoid
        // retaining large body buffers for later small requests.
        if (!read_only || message.matched_path || message.route_snapshot || !message.trailers.empty()
            || message.body.capacity() > response_batch::max_bytes || !batch->previous.prepare_next(repeated, message))
        {
            return batch_step::restart;
        }
        return batch_step::reuse;
    }

    // A batch cannot have observers, admission or error hooks. Ordinary
    // dispatch published the exact synchronous route from an immutable
    // table. Stop at the first request that needs the full dispatcher.
    struct pipeline_request
    {
        bool& complete;
        received_head& received;
        request_input& input;
        parsed_request& incoming;
        std::optional<response>& reply;
        std::size_t& count;
        std::chrono::steady_clock::time_point& now;
        bool& head_request;
        bool& keep_alive;
        bool& http10;
    };

    template <class Routes>
    batch_step continue_buffered(Routes& previous, pipeline_request state)
    {
        auto& [complete, received, input, incoming, reply, count, now, head_request, keep_alive, http10] = state;
        const auto& bounds = settings.options.bounds;
        auto& message = incoming.message;
        const auto& hint = previous.hint;
        const auto& owner = settings.origin ? *settings.origin : settings.handle;
        const auto* root = http::detail::handler_access::get(owner);
        if (!hint.router)
        {
            recent_route::start(previous, root);
        }
        if (hint.router != root || !hint.direct || !hint.direct->call_sync || !hint.direct->reads_request_sync
            || !message.connection)
        {
            return batch_step::dispatch;
        }
        for (;;)
        {
            // Recheck the current method, target, authority and constraints.
            if (http10 || message.form != http::target_form::origin || !message.keep_alive || incoming.frame.upgrade
                || message.route_snapshot || incoming.frame.early_data
                || count + 1 >= bounds.max_requests_per_connection || (settings.origin && !incoming.frame.site_host)
                || message.method == "CONNECT")
            {
                return batch_step::dispatch;
            }
            message.early_data = false;
            const auto* chosen = previous.select(message);
            if (!chosen || http::detail::route_authority_status(owner, message))
            {
                return batch_step::dispatch;
            }
            const auto length = incoming.frame.length.value_or(0);
            const bool buffered = incoming.frame.chunked
                                      ? consume_buffered_chunks(input, bounds, bounds.max_body_bytes, message.body)
                                      : consume_buffered_body(input, length, bounds.max_body_bytes, message.body);
            if (!buffered)
            {
                return batch_step::dispatch;
            }
            if (incoming.frame.chunked)
            {
                deadline.check();
            }
            deadline.pause();
            try
            {
                settings.cancellation.throw_if_cancelled();
                reply.emplace(handler_reply{*chosen, message});
                settings.cancellation.throw_if_cancelled();
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    throw;
                }
                throw parse_failure{500};
            }
            catch (...)
            {
                throw parse_failure{500};
            }
            if (reply->close || (settings.drain && settings.drain->requested()))
            {
                return batch_step::write;
            }
            const auto step = append_buffered(received, input, *reply, head_request, message, true, 0);
            if (step == batch_step::write)
            {
                keep_alive = true;
                return step;
            }
            reply.reset();
            if (step != batch_step::reuse)
            {
                return step;
            }
            advance(received, count, now, head_request);
            http10 = !accept_head(received, incoming, input, count, now, complete, nullptr, 0);
        }
    }

    task<bool> respond(
        received_head received,
        std::size_t& count,
        bool head_request,
        bool early,
        std::chrono::steady_clock::time_point now,
        [[maybe_unused]] std::string_view* prepared
    )
    {
        transferable = false;
        request_input input{pending};
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
            input.window = &window;
        }
        // Keep a single request in this frame. Only validated heads can
        // share its storage after a synchronous read-only call.
        std::optional<parsed_request> current;
        std::optional<response_buffer> single;
        unsigned retained = 0;
        send_stall stall(stream, settings.ticker.get(), settings.options.send_timeout);
        for (;;)
        {
            const auto& bounds = settings.options.bounds;
            auto& incoming = current.has_value() ? *current : current.emplace();
            auto* previous = batch ? batch->previous.cache() : nullptr;
            const auto repeated = previous ? previous->repeated : 0U;
            bool read_only = false;
            const handler* site = nullptr;
            bool complete = false;
            std::optional<response> reply;
            bool keep_alive = false;
            bool http10 = false;
            bool rejected = false;
            bool batchable = false;
            bool flushing = false;
            bool replacement = false;
            http::detail::handler_error_context failure;
            http::detail::request_delivery delivery;
            unsigned error_status = 0;
            try
            {
                http10 = !accept_head(received, incoming, input, count, now, complete, previous, retained);
                if constexpr (
                    std::is_same_v<Transport, tcp::stream> && std::is_same_v<Handler, handler>
                    && !http::detail::cache_request_fields
                )
                {
                    if (batch && !early)
                    {
                        const auto step = continue_buffered(
                            batch->previous,
                            {complete, received, input, incoming, reply, count, now, head_request, keep_alive, http10}
                        );
                        if (step == batch_step::flush || step == batch_step::restart)
                        {
                            recycle_request_head(incoming.message);
                            current.reset();
                            if (step == batch_step::flush)
                            {
                                input.compact();
                                break;
                            }
                            advance(received, count, now, head_request);
                            continue;
                        }
                    }
                }
                auto& message = incoming.message;
                if (!connection)
                {
                    connection = describe_connection(stream);
                }
                // A retained origin-form request already holds the session
                // connection. Avoid taking and dropping the same reference.
                if (!message.connection)
                {
                    message.connection = connection;
                }
                if (incoming.authority_default_port
                    && incoming.authority_default_port != (connection->secure ? 443 : 80))
                {
                    auto absolute = std::make_shared<connection_info>(*connection);
                    absolute->authority_default_port = incoming.authority_default_port;
                    message.connection = std::move(absolute);
                }
                message.early_data = early;
                if ((early || incoming.frame.early_data) && !early_method(message.method))
                {
                    reply = response{.status = 425, .body = "Too Early\n"};
                    rejected = true;
                }
                if constexpr (std::is_same_v<Handler, handler>)
                {
                    if (!reply)
                    {
                        if (settings.origin && incoming.frame.site_host && message.form == http::target_form::origin)
                        {
                            site = settings.origin;
                            error_status = http::detail::route_authority_status(*site, message);
                        }
                        else if (const auto* root = http::detail::handler_access::get(settings.handle))
                        {
                            error_status = root->resolve_authority(message, site);
                        }
                        if (error_status == 400 && settings.drain && settings.drain->counts)
                        {
                            settings.drain->counts->http1_errors.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                std::optional<std::size_t> admitted_body_limit;
                if (!reply && !error_status && settings.options.admit)
                {
                    admission selected;
                    try
                    {
                        selected = settings.options.admit(
                            request_head{
                                message.method,
                                message.target,
                                message.version,
                                message.headers,
                                incoming.frame.length,
                                message.chunked,
                                message.keep_alive,
                                message.connection.get(),
                                message.form
                            }
                        );
                    }
                    catch (const std::system_error& error)
                    {
                        if (error.code() == std::errc::operation_canceled)
                        {
                            throw;
                        }
                        error_status = 500;
                    }
                    catch (...)
                    {
                        error_status = 500;
                    }
                    deadline.check();
                    if (selected.rejection)
                    {
                        reply = std::move(*selected.rejection);
                        rejected = true;
                    }
                    else if (selected.max_body_bytes)
                    {
                        admitted_body_limit = selected.max_body_bytes;
                    }
                }
                if (!reply && !error_status)
                {
                    if constexpr (std::is_same_v<Handler, handler>)
                    {
                        if (const auto* route =
                                settings.may_stream
                                    ? http::detail::select_stream(site ? *site : settings.handle, message)
                                    : nullptr)
                        {
                            input.compact();
                            if (batch)
                            {
                                co_await flush_batch(stall, now);
                            }
                            auto& outgoing = reply.emplace(response{.content_type = {}});
                            // The selected function can borrow a live table even after the handler moves the request.
                            const auto pinned = message.route_snapshot;
                            if (settings.reports)
                            {
                                delivery.begin(*settings.reports, message, 0);
                            }
                            failure.remember(settings.options.on_error, message);
                            bool committed = false;
                            try
                            {
                                if (gather_body<Transport> && socket_wait && !http10 && !message.chunked
                                    && !incoming.frame.length.value_or(0) && message.method != "CONNECT"
                                    && message.header("Upgrade").empty() && !bounds.max_streamed_body_bytes
                                    && !http::wants_event_stream(message))
                                {
                                    if (const auto* proxy = route->template target<http::proxy_route>())
                                    {
                                        deadline.pause();
                                        if (!forwarded_fields)
                                        {
                                            forwarded_fields = std::make_unique<std::string>();
                                        }
                                        if (!co_await forward_bodyless(
                                                stream,
                                                *proxy,
                                                incoming,
                                                outgoing,
                                                message.keep_alive && count + 1 < bounds.max_requests_per_connection,
                                                stall,
                                                settings.drain,
                                                committed,
                                                *socket_wait,
                                                *forwarded_fields,
                                                delivery.get()
                                            ))
                                        {
                                            co_return false;
                                        }
                                        recycle_request_head(message);
                                        co_return true;
                                    }
                                }
                                if (!co_await serve_stream(
                                        stream,
                                        pending,
                                        incoming,
                                        *route,
                                        bounds,
                                        admitted_body_limit,
                                        message.keep_alive && count + 1 < bounds.max_requests_per_connection,
                                        committed,
                                        deadline,
                                        stall,
                                        settings.drain,
                                        delivery.get()
                                    ))
                                {
                                    co_return false;
                                }
                                co_return true;
                            }
                            catch (const parse_failure&)
                            {
                                if (committed)
                                {
                                    co_return false;
                                }
                                throw;
                            }
                            catch (const std::system_error& error)
                            {
                                if (!settings.options.on_error || http::detail::disconnected(error.code())
                                    || error.code() == std::errc::timed_out || !stream.is_open())
                                {
                                    throw;
                                }
                                replacement = failure.report(settings.options.on_error, outgoing, committed);
                                if (committed || !replacement)
                                {
                                    throw;
                                }
                                throw parse_failure{500};
                            }
                            catch (...)
                            {
                                replacement = failure.report(settings.options.on_error, outgoing, committed);
                                if (committed)
                                {
                                    co_return false;
                                }
                                throw parse_failure{500};
                            }
                        }
                    }
                    // A buffered route does not switch protocols: CONNECT is refused, and an Upgrade request is
                    // answered over HTTP/1.1 as if it had not asked (RFC 9110 section 7.8), on a connection that then
                    // closes.
                    if (message.method == "CONNECT")
                    {
                        throw parse_failure{501};
                    }
                    const auto body_limit = admitted_body_limit.value_or(bounds.max_body_bytes);
                    const auto length = incoming.frame.length.value_or(0);
                    const bool buffered = incoming.frame.chunked
                                              ? consume_buffered_chunks(input, bounds, body_limit, message.body)
                                              : consume_buffered_body(input, length, body_limit, message.body);
                    if (!buffered && !std::is_same_v<Transport, tcp::stream> && !incoming.frame.chunked
                        && !input.borrowed.empty())
                    {
                        // A partial TLS body is still in the authenticated
                        // record. Copy its prefix directly to the final buffer
                        // before the next read invalidates the loan. We have
                        // already received body bytes, so no 100 is needed.
                        co_await read_fixed_body(
                            stream,
                            {std::exchange(input.borrowed, {}), 0, false},
                            pending,
                            length,
                            message.body
                        );
                    }
                    else if (!buffered)
                    {
                        input.compact();
                        if (batch)
                        {
                            co_await flush_batch(stall, now);
                        }
                        if (incoming.frame.expect_continue && pending.empty())
                        {
                            co_await stream.write_all(pace::as_bytes(continue_response));
                        }
                        co_await read_body(
                            stream,
                            pending,
                            incoming.frame,
                            bounds,
                            body_limit,
                            message.body,
                            message.trailers
                        );
                    }
                    if (!buffered || incoming.frame.chunked)
                    {
                        deadline.check();
                    }
                }
            }
            catch (const parse_failure& error)
            {
                // Never return a partially filled array to the worker spare.
                if (!complete)
                {
                    incoming.message.headers.clear();
                }
                error_status = error.status;
                note_error(error_status);
            }
            // The request has arrived (or failed); the handler and the response are not bounded by its deadlines.
            deadline.pause();
            if (error_status)
            {
                if (!replacement)
                {
                    reply = response{.status = error_status, .body = std::string(reason(error_status)) + "\n"};
                }
            }
            else if (!reply)
            {
                keep_alive = incoming.message.keep_alive && count + 1 < bounds.max_requests_per_connection
                             && !incoming.frame.upgrade;
                try
                {
                    const auto* routed =
                        settings.reports
                            ? delivery.begin(*settings.reports, incoming.message, incoming.message.body.size())
                            : nullptr;
                    failure.remember(settings.options.on_error, incoming.message);
                    // The session owns the handler and the request throughout dispatch.
                    if constexpr (std::is_same_v<Handler, handler>)
                    {
                        auto& message = incoming.message;
                        const auto& target = routed ? *routed : site ? *site : settings.handle;
                        // A body read can flush the batch. Do not borrow its
                        // route hint until all request bytes are accounted for.
                        auto* hint = batch ? batch->previous.route(repeated) : nullptr;
                        const auto* chosen = recent_route::resolve(target, message, reply, hint);
                        if (chosen && chosen->call_sync && !message.route_snapshot)
                        {
                            settings.cancellation.throw_if_cancelled();
                            batchable = batch || !input.remaining().empty();
                            read_only = chosen->reads_request_sync;
                            reply.emplace(handler_reply{*chosen, message});
                            settings.cancellation.throw_if_cancelled();
                        }
                        else if (chosen)
                        {
                            input.compact();
                            if (batch)
                            {
                                flushing = true;
                                co_await flush_batch(stall);
                                flushing = false;
                            }
                            // A static handler and its request stay alive in this session.
                            // Dynamic dispatch still needs its coroutine's selection pin.
                            if (chosen->start_async && !message.route_snapshot)
                            {
                                settings.cancellation.throw_if_cancelled();
                                http::detail::handler_base::async_binding active;
                                reply = co_await chosen->start_async(*chosen, message, active);
                                // A factory can return a task bound to another token.
                                settings.cancellation.throw_if_cancelled();
                            }
                            else
                            {
                                reply = co_await chosen->call(message, true);
                            }
                        }
                    }
                    else
                    {
                        input.compact();
                        reply = co_await settings.handle(std::move(incoming.message));
                    }
                }
                catch (const std::system_error& error)
                {
                    if (flushing || error.code() == std::errc::operation_canceled)
                    {
                        throw;
                    }
                    // A throwing synchronous handler leaves its optional empty.
                    if (!reply)
                    {
                        reply.emplace(response{.content_type = {}});
                    }
                    if (!http::detail::disconnected(error.code()))
                    {
                        replacement = failure.report(settings.options.on_error, *reply, false);
                    }
                    error_status = 500;
                }
                catch (...)
                {
                    if (flushing)
                    {
                        throw;
                    }
                    if (!reply)
                    {
                        reply.emplace(response{.content_type = {}});
                    }
                    replacement = failure.report(settings.options.on_error, *reply, false);
                    error_status = 500;
                }
                if (error_status)
                {
                    if (!replacement)
                    {
                        reply = response{.status = 500, .body = "Internal Server Error\n"};
                    }
                    keep_alive = false;
                }
            }
            if (!reply) [[unlikely]]
            {
                throw std::logic_error("HTTP/1 dispatch completed without a response");
            }
            auto& outgoing = *reply;
            keep_alive = keep_alive && !outgoing.close && !(settings.drain && settings.drain->requested());
            if constexpr (std::is_same_v<Transport, tcp::stream> && std::is_same_v<Handler, handler>)
            {
                if (batchable && keep_alive && !http10 && !settings.reports && !settings.options.admit
                    && !settings.options.on_error)
                {
                    const auto step =
                        append_buffered(received, input, outgoing, head_request, incoming.message, read_only, repeated);
                    if (step != batch_step::write)
                    {
                        retained = repeated;
                        if (step != batch_step::reuse)
                        {
                            retained = 0;
                            recycle_request_head(incoming.message);
                            current.reset();
                        }
                        if (step == batch_step::flush)
                        {
                            input.compact();
                            break;
                        }
                        // This batch already owns the reply and we saw the next complete
                        // head. Stay in the active frame only while the batch has room.
                        // Reapply the normal per-request budgets and cancellation check.
                        advance(received, count, now, head_request);
                        early = false;
                        continue;
                    }
                }
            }
            // A shared reply can alias the request. Otherwise another
            // connection can reuse its storage while this write waits.
            const bool defer_recycle = static_cast<bool>(outgoing.shared_body);
            if (!defer_recycle)
            {
                recycle_request_head(incoming.message);
            }
            input.compact();
            if constexpr (std::is_same_v<Transport, tcp::stream> && std::is_same_v<Handler, handler>)
            {
                if (batch)
                {
                    co_await flush_batch(stall);
                }
            }
            if constexpr (gather_body<Transport>)
            {
                if (!delivery.get() && keep_alive && !head_request && !http10 && pending.empty())
                {
#if defined(__linux__)
                    if (prepared && deadline.can_watch_write(settings.options.send_timeout)
                        && socket_completion_access::enabled(stream.context(), false))
                    {
                        *prepared = response_prefix::copy_inline(window, outgoing);
                        if (!prepared->empty())
                        {
                            http::response_body_buffer::release(outgoing.body);
                            co_return true;
                        }
                    }
#endif
                    // On readiness backends a small write often completes
                    // immediately. Use the batch sender's short-write and
                    // cancellation handling without allocating a batch.
                    if (!prepared && !socket_completion_access::enabled(stream.context(), false))
                    {
                        if (const auto prefix = response_prefix::inline_head(outgoing); !prefix.empty())
                        {
                            auto& bytes = single.emplace().bytes;
                            bytes.reserve(prefix.size() + outgoing.body.size());
                            bytes.assign(prefix).append(outgoing.body);
                            http::response_body_buffer::release(outgoing.body);
                            current.reset();
                            break;
                        }
                    }
                }
            }
            auto writing = write_response(
                stream,
                outgoing,
                keep_alive,
                head_request,
                http10,
                stall,
                nullptr,
                delivery.get(),
                socket_wait ? &*socket_wait : nullptr
            );
            bool sent;
            if constexpr (std::is_same_v<Transport, tcp::stream>)
            {
                // No handler or delivery callback runs during this write. The
                // connection's cancellation registration can cover all its sends.
                if (socket_wait && !delivery.get())
                {
                    sent = co_await socket_wait->run(stream, std::move(writing));
                }
                else
                {
                    sent = co_await std::move(writing);
                }
            }
            else
            {
                sent = co_await std::move(writing);
            }
            if (!sent)
            {
                co_return false;
            }
            if (!keep_alive)
            {
                const bool unread_body = (rejected || error_status) && complete
                                         && (incoming.frame.chunked || incoming.frame.length.value_or(0));
                co_await close_after_response(stream, unread_body);
            }
            if (defer_recycle)
            {
                recycle_request_head(incoming.message);
                if (!outgoing.headers.empty())
                {
                    http::detail::idle_file_headers::local().put(outgoing);
                }
            }
            transferable = keep_alive;
            co_return keep_alive;
        }

        // An early flush still needs this frame for the rest of the request.
        // A complete batch can be sent after the response task is destroyed.
        if constexpr (std::is_same_v<Transport, tcp::stream>)
        {
#if defined(__linux__)
            if (prepared && deadline.can_watch_write(settings.options.send_timeout)
                && socket_completion_access::enabled(stream.context(), false))
            {
                // A drained pipeline must post another receive. Try one bounded
                // send first so a complete batch needs no extra ring round trip.
                // With buffered input keep the normal scheduling boundary.
                std::size_t sent = 0;
                if (pending.empty() && batch->count > 1)
                {
                    settings.cancellation.throw_if_cancelled();
                    tcp::gather_write::single_send guard(stream);
                    const auto n =
                        ::send(stream.native_handle(), batch->bytes.get(), batch->size, MSG_DONTWAIT | MSG_NOSIGNAL);
                    sent = guard.sent(
                        n < 0 ? socket_io_result{.error = {errno, std::generic_category()}}
                              : socket_io_result{.value = static_cast<int>(n)}
                    );
                    if (sent == batch->size)
                    {
                        response_batch::recycle(std::move(batch));
                        settings.cancellation.throw_if_cancelled();
                        transferable = true;
                        co_return true;
                    }
                }
                // The owner keeps the suffix alive through short and stalled writes.
                *prepared = response_batch::prepare_send(batch, window).substr(sent);
                co_return true;
            }
#endif
            try
            {
                // Both sources own the complete bytes through a partial write.
                settings.cancellation.throw_if_cancelled();
                const auto wire =
                    single ? std::string_view(single->bytes) : response_batch::prepare_send(batch, window);
                if (auto write = start_write(stream, wire, {}, stall))
                {
                    if (socket_wait)
                    {
                        co_await socket_wait->run(stream, std::move(*write));
                    }
                    else
                    {
                        co_await std::move(*write);
                    }
                }
                settings.cancellation.throw_if_cancelled();
            }
            catch (const std::system_error&)
            {
                // Closing a stalled socket wakes both readiness and posted
                // writes with a transport error. A parent cancellation wins.
                settings.cancellation.throw_if_cancelled();
                stall.end();
                throw;
            }
            stall.end();
            if (!single)
            {
                response_batch::finish_send(batch, window);
            }
            transferable = true;
        }
        co_return true;
    }
};

struct borrowed_session
{
    gateway::keep_alive_transfer* transfer;
    std::chrono::steady_clock::time_point accepted;

    gateway::keep_alive_position position() const noexcept
    {
        return transfer && transfer->position.served ? transfer->position : gateway::keep_alive_position{0, accepted};
    }

    bool can_move() const noexcept
    {
        return transfer != nullptr;
    }

    bool requested(std::size_t served) const
    {
        return transfer->requested(served);
    }

    template <class Transport>
    bool retry(Transport&, drain_signal*) const noexcept
    {
        // The awaiting owner decides whether to hand off the socket.
        return false;
    }
};

struct accepted_root
{
    group_access::isolated_root lifetime;
    gateway::connection_slot slot;
    const gateway_worker& worker;
    gateway::keep_alive_position cursor;
    gateway::worker_activity::sample sample{};
    std::size_t target = worker.index;

    gateway::keep_alive_position position() const noexcept
    {
        return cursor.served ? cursor : gateway::keep_alive_position{};
    }

    bool can_move() const noexcept
    {
        return worker.balance != nullptr;
    }

    bool requested(std::size_t served)
    {
        gateway::keep_alive_transfer next{worker.balance->activity, worker.index, {}, sample};
        const bool move = next.requested(served);
        sample = next.sample;
        if (move)
        {
            target = next.target;
            cursor = next.position;
        }
        return move;
    }

    bool retry(tcp::stream& stream, drain_signal* drain)
    {
        if (target == worker.index || (drain && drain->requested()))
        {
            return false;
        }
        lifetime.check();
        if (worker.balance->move_idle(worker.index, target, stream, slot, cursor))
        {
            return false;
        }
        // The inbox filled or closed. Resume the same socket without a
        // preface, preserving both the request count and the idle budget.
        target = worker.index;
        return true;
    }
};

// The group joins all accepted roots before releasing its settings. Borrowed
// connections keep their own value, including the awaiting task's cancellation.
template <class Handler, class Owner>
using session_input = std::
    conditional_t<std::is_same_v<Owner, accepted_root>, const session_settings<Handler>&, session_settings<Handler>>;

template <bool direct, class Socket, class Handler, class Owner>
task<void> run_session(
    Socket stream,
    session_input<Handler, Owner> settings,
    std::string pending,
    pace::deadline first_head,
    Owner owner
)
{
    using transport_type = std::remove_reference_t<Socket>;
    try
    {
        if constexpr (!std::is_same_v<Owner, accepted_root>)
        {
            settings.initialize(stream.context(), co_await this_task::cancellation());
        }
        do
        {
            if constexpr (std::is_same_v<Owner, accepted_root>)
            {
                owner.lifetime.check();
                stream.set_no_delay();
            }
            const auto& bounds = settings.options.bounds;
            server_session<transport_type, Handler> session{stream, settings, pending};
            tcp::stream* socket = nullptr;
            if constexpr (std::is_same_v<transport_type, tcp::stream>)
            {
                socket = &stream;
            }
#ifdef PACE_HAS_TLS
            else if constexpr (std::is_base_of_v<tls::stream, transport_type>)
            {
                socket = tls::detail::driver::tcp_transport(stream);
            }
#endif
            auto* wait = socket ? &session.socket_wait.emplace(stream.context(), settings.cancellation, settings.shared)
                                : nullptr;
            if constexpr (requires { stream.take_early_data(); })
            {
                auto early = stream.take_early_data();
                if (!early.empty())
                {
                    pending.assign(reinterpret_cast<const char*>(early.data()), early.size());
                }
            }
            // A graceful stop closes a kept-alive connection while it waits for its next request with nothing of one
            // received. The first request of a new connection may already be on its way; the first-head deadline bounds
            // it.
            drain_signal::subscription drain_subscription{
                settings.drain,
                [&session]
                {
                    if (session.idle && session.pending.empty())
                    {
                        session.drained = true;
                        session.stream.close();
                    }
                }
            };
            // Only the first iteration resumes a transferred idle budget.
            auto initial = owner.position();
            for (std::size_t count = initial.served; count < bounds.max_requests_per_connection; ++count)
            {
                if (count != 0 && settings.drain && settings.drain->requested() && pending.empty())
                {
                    co_return;
                }
                bool head_request = false;
                // One clock read starts both deadlines.
                const auto started = std::exchange(initial.idle_since, {});
                const bool resumed = started != std::chrono::steady_clock::time_point{};
                const auto now = resumed ? started
                                 : settings.options.request_timeout || settings.options.header_timeout
                                     ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
                session.deadline.start(
                    stream,
                    settings.shorter_head ? settings.options.header_timeout : settings.options.request_timeout,
                    now
                );
                // Time queued at the destination counts against both request budgets.
                if (resumed && session.deadline.expired())
                {
                    co_return;
                }
                bool early = false;
                if constexpr (requires { stream.read_application; })
                {
                    early = !pending.empty() && !stream.read_application;
                }
                const auto head_deadline = count == 0 ? first_head : pace::deadline{};
                received_head received;
                try
                {
                    session.idle = count != 0;
                    std::size_t size = 0;
                    if constexpr (std::is_same_v<transport_type, tcp::stream>)
                    {
                        if (wait && pending.empty() && bounds.max_header_bytes
                            && head_deadline.time() == pace::deadline::clock::time_point::max())
                        {
                            // A single receive often contains the whole head. Keep the
                            // wait in this frame and parse through the normal path.
                            if constexpr (direct)
                            {
                                request_window::release_empty(pending);
                                const auto buffer = session.window.receive_buffer(0, bounds.max_header_bytes);
                                socket_io_result result;
                                {
                                    auto read = tcp::read_hint::post(stream, buffer);
                                    result = co_await socket_deadline::posted(*wait, stream, read);
                                }
                                // Release the read guard before falling back to readiness.
                                if (result.supported)
                                {
                                    size = request_window::received_size(result);
                                }
                                else
                                {
                                    size = co_await wait->run(stream, tcp::read_hint::retry(stream, buffer));
                                }
                                if (!size)
                                {
                                    co_return;
                                }
                            }
                            else if (
                                !session.window.capacity
                                && (tcp::read_hint::needs_readiness(stream)
                                    || (!count && !pace::detail::proxy_policy::pending(stream)
                                        && !tcp::read_hint::completion(stream)))
                            )
                            {
                                // A plain listener can receive a complete first head
                                // immediately. EAGAIN parks in this frame without
                                // retaining a child reader or buffer.
                                request_window::release_empty(pending);
                                auto guard = tcp::read_hint::reserve_read(stream);
                                bool wait_first = tcp::read_hint::needs_readiness(stream);
                                for (;;)
                                {
                                    if (wait_first)
                                    {
                                        socket_completion_access::watched_read readable(
                                            stream.context(),
                                            stream.native_handle()
                                        );
                                        if (auto error = co_await socket_deadline::posted(*wait, stream, readable))
                                        {
                                            throw std::system_error(error.code(), "TCP read_some");
                                        }
                                    }
                                    else
                                    {
                                        settings.cancellation.throw_if_cancelled();
                                    }
                                    if (const auto n = session.window.read_ready(stream, bounds.max_header_bytes))
                                    {
                                        if (!wait_first)
                                        {
                                            settings.cancellation.throw_if_cancelled();
                                        }
                                        size = *n;
                                        if (!size)
                                        {
                                            session.window.release_consumed();
                                            co_return;
                                        }
                                        break;
                                    }
                                    wait_first = true;
                                }
                            }
                        }
                    }
                    // Only form a view once the bytes have arrived. No
                    // previous head needs to live across the read above.
                    std::string_view bytes = pending;
                    if constexpr (std::is_same_v<transport_type, tcp::stream>)
                    {
                        if (size)
                        {
                            bytes = as_string_view({session.window.bytes.get(), size});
                        }
                    }
                    if (!bytes.empty() && (count || std::is_same_v<transport_type, tcp::stream>))
                    {
                        // Only prefetched data can exceed the head limit or carry
                        // a finite first deadline. Fall back for error reporting.
                        const auto end = header_scan::find_fields_end(bytes);
                        if (end != std::string_view::npos
                            && (size || (end + 4 <= bounds.max_header_bytes && !head_deadline.expired())))
                        {
                            if (!size)
                            {
                                settings.cancellation.throw_if_cancelled();
                            }
                            head_request = bytes.starts_with("HEAD ");
                            received = received_head{bytes, end + 4, !size};
                        }
                        else if constexpr (std::is_same_v<transport_type, tcp::stream>)
                        {
                            if (size)
                            {
                                request_window::save_fragment(pending, bytes);
                                session.window.release_consumed();
                            }
                        }
                    }
                    if (received.size == 0)
                    {
                        auto reading =
                            read_request_head(stream, pending, session.window, bounds, head_request, head_deadline);
                        if (wait)
                        {
                            auto next = co_await wait->run(*socket, std::move(reading));
                            if (!next)
                            {
                                co_return;
                            }
                            received = *next;
                        }
                        else
                        {
                            auto next = co_await std::move(reading);
                            if (!next)
                            {
                                co_return;
                            }
                            received = *next;
                        }
                    }
                    session.idle = false;
                }
                catch (const std::system_error& error)
                {
                    session.idle = false;
                    const bool expired = session.deadline.expired();
                    // Nothing of a next request arrived: the connection ended between requests, by staying idle past
                    // header_timeout or request_timeout, by a graceful stop, or because the peer closed or reset it.
                    if (pending.empty()
                        && (expired || session.drained || error.code() != std::errc::operation_canceled))
                    {
                        co_return;
                    }
                    if (expired)
                    {
                        throw std::system_error(
                            std::make_error_code(std::errc::timed_out),
                            "HTTP request head timed out"
                        );
                    }
                    throw;
                }
                if (received.error_status)
                {
                    co_await session.reject_head(received.error_status, head_request);
                    co_return;
                }
                std::string_view wire;
                if (!co_await session.respond(received, count, head_request, early, now, direct ? &wire : nullptr))
                {
                    co_return;
                }
#if defined(__linux__)
                if constexpr (direct)
                {
                    // Only the connection's window or its owned batch can supply this
                    // view. The request and response frame is gone before we suspend.
                    if (!wire.empty())
                    {
                        try
                        {
                            session.deadline.start(stream, settings.options.send_timeout);
                            {
                                tcp::gather_write::single_send sending(stream);
                                auto work = sending.post(pace::as_bytes(wire));
                                const auto result = co_await socket_deadline::posted(*wait, stream, work);
                                const auto sent = sending.sent(result);
                                wire.remove_prefix(sent);
                                if (sent && !wire.empty())
                                {
                                    session.deadline.start(stream, settings.options.send_timeout);
                                }
                            }
                            // Release the exclusive writer before retrying just the suffix.
                            if (!wire.empty())
                            {
                                co_await wait->run(stream, stream.write_all(pace::as_bytes(wire)));
                            }
                        }
                        catch (const std::system_error&)
                        {
                            settings.cancellation.throw_if_cancelled();
                            session.deadline.finish_write();
                            throw;
                        }
                        session.deadline.finish_write();
                        response_batch::finish_send(session.batch, session.window);
                        settings.cancellation.throw_if_cancelled();
                        session.transferable = true;
                    }
                }
#endif
                if (owner.can_move() && session.transferable && pending.empty()
                    && !(settings.drain && settings.drain->requested()) && owner.requested(count + 1))
                {
                    // Leave the session scope before detaching the socket. No
                    // timer, drain subscription or read may follow it to a peer.
                    break;
                }
            }
        } while (owner.retry(stream, settings.drain));
    }
    catch (...)
    {
        // Accepted roots isolate failures. Borrowed streams report them
        // to their caller, as before.
        if constexpr (!std::is_same_v<Owner, accepted_root>)
        {
            throw;
        }
    }
}

template <class Transport, class Handler>
task<void> process_connection(
    Transport& stream,
    const Handler& handle,
    const server_options& options,
    std::string pending = {},
    pace::deadline first_head = {},
    drain_signal* drain = nullptr,
    gateway::keep_alive_transfer* transfer = nullptr,
    std::chrono::steady_clock::time_point started = {},
    socket_cancellations* shared = nullptr
)
{
#if defined(__linux__)
    // Keep the native receive state out of idle readiness connections.
    if constexpr (std::is_same_v<Transport, tcp::stream>)
    {
        if (tcp::read_hint::completion(stream))
        {
            return run_session<true, Transport&, Handler>(
                stream,
                session_settings<Handler>{handle, options, drain, shared},
                std::move(pending),
                first_head,
                borrowed_session{transfer, started}
            );
        }
    }
#endif
    return run_session<false, Transport&, Handler>(
        stream,
        session_settings<Handler>{handle, options, drain, shared},
        std::move(pending),
        first_head,
        borrowed_session{transfer, started}
    );
}

template <class Transport>
task<response> exchange_upgrade(
    Transport& stream,
    const request& outgoing,
    std::string& pending,
    limits bounds,
    const response_head_handler& informational
)
{
    try
    {
        std::string encoded;
        encode_request(outgoing, encoded, true);
        co_await stream.write_all(pace::as_bytes(encoded));
        response result{.body = {}, .content_type = {}};
        co_await read_response(stream, result, pending, bounds, outgoing.method, true, nullptr, informational);
        co_return result;
    }
    catch (const parse_failure&)
    {
        throw protocol_error("invalid HTTP upgrade response");
    }
}

void default_host(request& outgoing, std::string host, std::uint16_t port, std::uint16_t default_port)
{
    if (!outgoing.headers.contains(header_names::host))
    {
        // The endpoint/name is an unbracketed numeric literal; HTTP authority
        // syntax needs brackets to distinguish its colons from the port.
        if (host.find(':') != std::string::npos && !host.starts_with('['))
        {
            host = "[" + host + "]";
        }
        if (port != default_port)
        {
            host += ":" + std::to_string(port);
        }
        outgoing.headers.push_back({"Host", std::move(host)});
    }
}

#ifdef PACE_HAS_PROXY
void check_http_protocol(const proxy::stream&)
{
}
#endif
void check_http_protocol(const tcp::stream&)
{
}

void check_http_protocol(const any_stream& stream)
{
    const auto protocol = stream.selected_protocol();
    if (!protocol.empty() && protocol != "http/1.1")
    {
        throw std::invalid_argument("HTTP/1.1 transport negotiated another ALPN protocol");
    }
}
#ifdef PACE_HAS_TLS
void check_http_protocol(const tls::stream& stream)
{
    const auto protocol = stream.selected_protocol();
    if (!protocol.empty() && protocol != "http/1.1")
    {
        throw std::invalid_argument("HTTP/1.1 transport negotiated another ALPN protocol");
    }
}
#endif
} // namespace

task<std::string_view> gateway_body::read()
{
    if (!prefix.empty())
    {
        remaining -= prefix.size();
        co_return std::exchange(prefix, {});
    }
    // The downstream writer released the previous view. Overwrite the same
    // allocation, even for a short tail. Waiting for epoll needs no storage.
    const auto capacity = window > shared_capacity ? gateway_capacity : shared_capacity;
    tcp::read_hint::storage scratch{std::min(remaining, window), gateway_spare(window), storage, capacity};
    std::size_t n;
    if (probe)
    {
        n = co_await tcp::read_hint::receive(*stream, scratch);
    }
    else
    {
        n = co_await stream->read_some(scratch.acquire());
    }
    if (!n)
    {
        throw parse_failure{400};
    }
    remaining -= n;
    co_return std::string_view(reinterpret_cast<const char*>(storage.get()), n);
}

std::string_view request_head::header(std::string_view name) const noexcept
{
    for (const auto& field : headers)
    {
        if (iequals(field.name, name))
        {
            return field.value;
        }
    }
    return {};
}

namespace
{
void validate_client_options(const client_options& options)
{
    if (options.tls)
    {
        throw std::invalid_argument("HTTP/1 client_options::tls requires an https URL");
    }
    if ((options.close_policy != client_close_policy::no_wait && options.close_policy != client_close_policy::graceful)
        || options.close_linger.count() < 0)
    {
        throw std::invalid_argument("HTTP client close policy must be valid and its timeout nonnegative");
    }
}

// The one-shot calls route through options.proxy, which needs the proxy module.
void validate_call_options(const client_options& options)
{
    validate_client_options(options);
#ifndef PACE_HAS_PROXY
    if (options.proxy)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "proxy routes require PACE proxy support"
        );
    }
#endif
}

template <class Transport>
task<void> produce_body(
    Transport& stream,
    http::request_stream& body,
    const limits& bounds,
    bool& uploaded,
    bool& writing
)
{
    auto remaining = body.content_length ? body.content_length : bounds.max_streamed_body_bytes;
    const auto token = co_await this_task::cancellation();
    while (body.upload)
    {
        token.throw_if_cancelled();
        auto bytes = co_await body.upload();
        token.throw_if_cancelled();
        if (bytes.empty())
        {
            break;
        }
        if (remaining)
        {
            if (bytes.size() > *remaining)
            {
                throw std::invalid_argument("HTTP/1 upload exceeds its length or limit");
            }
            *remaining -= bytes.size();
        }
        writing = true;
        if (body.content_length)
        {
            co_await stream.write_all(pace::as_bytes(bytes));
        }
        else
        {
            std::string chunk;
            append_chunk(chunk, bytes);
            co_await stream.write_all(pace::as_bytes(chunk));
        }
        writing = false;
    }
    if (body.content_length && remaining.value_or(0))
    {
        throw std::invalid_argument("incomplete HTTP/1 upload");
    }
    if (!body.content_length)
    {
        auto trailers = body.trailers ? body.trailers() : header_map{};
        (void)trailer_declaration(trailers);
        const auto end = encode_chunks({}, trailers);
        writing = true;
        co_await stream.write_all(pace::as_bytes(end));
    }
    uploaded = true;
}

template <class Transport>
task<void> stream_exchange(
    Transport& stream,
    response& incoming,
    std::string& pending,
    std::string& window,
    const limits& bounds,
    std::string_view method,
    bool& uploaded,
    bool sequential,
    bool* started,
    client_flow& flow
)
{
    auto read = [&]
    {
        return read_response(
            stream,
            incoming,
            pending,
            bounds,
            method,
            false,
            started,
            flow.body.informational,
            &window,
            nullptr,
            &flow
        );
    };
    bool writing = false;
    if (uploaded || sequential)
    {
        if (!uploaded)
        {
            co_await produce_body(stream, flow.body, bounds, uploaded, writing);
        }
        co_await read();
        co_return;
    }
    cancellation_source stop;
    flow.upload = &stop;
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            stop.link(group.token());
            (void)group.spawn(
                [&]() -> task<void>
                {
                    try
                    {
                        co_await task_access::bind(
                            produce_body(stream, flow.body, bounds, uploaded, writing),
                            stop.token()
                        );
                    }
                    catch (const std::system_error& error)
                    {
                        if (stop.token().error() && error.code() == std::errc::operation_canceled)
                        {
                            co_return;
                        }
                        // Only a failed transport write may race a valid final reply. Propagate producer errors.
                        if (writing
                            && (error.code() == std::errc::broken_pipe || error.code() == std::errc::connection_reset
                                || error.code() == std::errc::connection_aborted
                                || error.code() == std::errc::not_connected))
                        {
                            co_return;
                        }
                        stream.close();
                        throw;
                    }
                    catch (...)
                    {
                        stream.close();
                        throw;
                    }
                }
            );
            try
            {
                co_await read();
            }
            catch (...)
            {
                stream.close();
                throw;
            }
            if (!uploaded)
            {
                stream.close();
            }
        }
    );
}

template <class Transport>
task<void> upload_request(
    Transport& stream,
    std::string_view encoded,
    std::string_view body,
    bool& uploaded,
    std::exception_ptr& upload_failure,
    const bool& abandoned
)
{
    try
    {
        co_await write_parts(stream, encoded, body);
        uploaded = true;
    }
    catch (const std::system_error& error)
    {
        if (abandoned)
        {
            // The response is complete and the transport was closed under this write.
            co_return;
        }
        if (error.code() != std::errc::broken_pipe && error.code() != std::errc::connection_reset
            && error.code() != std::errc::connection_aborted && error.code() != std::errc::not_connected)
        {
            throw;
        }
        // The peer may have closed after sending a valid final response. Let the reader finish.
        upload_failure = std::current_exception();
    }
}

template <class Transport>
task<void> exchange_upload(
    Transport& transport,
    response& result,
    std::string_view encoded,
    std::string_view body,
    std::string& pending,
    std::string& window,
    const limits& bounds,
    std::string_view method,
    bool& uploaded,
    bool* response_started,
    const response_head_handler& informational
)
{
    decltype(auto) stream = relay_access::endpoint(transport);
    std::exception_ptr upload_failure;
    bool abandoned = false;
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            const auto cancellation = co_await this_task::cancellation();
            (void)group.spawn(upload_request(stream, encoded, body, uploaded, upload_failure, abandoned));
            try
            {
                co_await read_response(
                    stream,
                    result,
                    pending,
                    bounds,
                    method,
                    false,
                    response_started,
                    informational,
                    &window
                );
                if (!uploaded)
                {
                    // The connection is retired. A stream that ignores task cancellation (a custom transport) would
                    // keep a write to a peer that stopped reading suspended, so close it before cancelling; TCP
                    // observes the cancellation and closes gracefully afterwards.
                    abandoned = true;
                    if constexpr (!std::is_same_v<Transport, tcp::stream>)
                    {
                        transport.close();
                    }
                    group.cancel();
                }
            }
            catch (...)
            {
                if (upload_failure && !cancellation.error())
                {
                    std::rethrow_exception(upload_failure);
                }
                throw;
            }
        }
    );
}
} // namespace

template <class Transport>
basic_connection<Transport>::basic_connection(Transport stream, limits bounds, client_options options)
    : stream_(std::move(stream))
    , bounds_(bounds)
    , options_(options)
{
    validate_client_options(options_);
}

template <class Transport>
task<response> basic_connection<Transport>::request(http::request outgoing)
{
    response result{.body = {}, .content_type = {}};
    co_await client_access::send_impl(*this, outgoing, result, nullptr);
    co_return result;
}

template <class Transport>
task<response> basic_connection<Transport>::request(http::request outgoing, response_head_handler informational)
{
    response result{.body = {}, .content_type = {}};
    co_await client_access::send_impl(*this, outgoing, result, nullptr, informational);
    co_return result;
}

bool valid_websocket_key(std::string_view key) noexcept
{
    return websocket::valid_key(key);
}

std::string websocket_accept(std::string_view key)
{
    if (!valid_websocket_key(key))
    {
        throw std::invalid_argument("invalid Sec-WebSocket-Key");
    }
    return websocket::accept_key(key);
}

bool valid_websocket_protocol(std::string_view offered, std::string_view selected) noexcept
{
    if (offered.empty())
    {
        return selected.empty();
    }
    bool found = selected.empty();
    for (;;)
    {
        const auto comma = offered.find(',');
        const auto token = trim(offered.substr(0, comma));
        if (!valid_token(token))
        {
            return false;
        }
        found = found || token == selected;
        if (comma == std::string_view::npos)
        {
            return found;
        }
        offered.remove_prefix(comma + 1);
    }
}

namespace
{
bool single_field(const header_map& fields, std::string_view name)
{
    return std::ranges::count_if(fields, [&](const auto& field) { return iequals(field.name, name); }) == 1;
}

bool valid_upgrade_offer(const request& outgoing)
{
    const auto protocol = outgoing.header("Upgrade");
    const auto slash = protocol.find('/');
    if ((!outgoing.version.empty() && outgoing.version != "HTTP/1.1") || !outgoing.keep_alive || !outgoing.body.empty()
        || outgoing.chunked || !outgoing.trailers.empty() || !single_field(outgoing.headers, "Upgrade")
        || !valid_token(protocol.substr(0, slash))
        || (slash != std::string_view::npos && !valid_token(protocol.substr(slash + 1))))
    {
        return false;
    }
    if (!iequals(protocol, "websocket"))
    {
        return true;
    }
    return outgoing.method == "GET" && single_field(outgoing.headers, "Sec-WebSocket-Key")
           && valid_websocket_key(outgoing.header("Sec-WebSocket-Key"))
           && single_field(outgoing.headers, "Sec-WebSocket-Version")
           && outgoing.header("Sec-WebSocket-Version") == "13"
           && std::ranges::all_of(
               outgoing.headers,
               [](const auto& field)
               {
                   return !iequals(field.name, "Sec-WebSocket-Protocol")
                          || (!field.value.empty() && valid_websocket_protocol(field.value, {}));
               }
           );
}

void validate_switch(const request& outgoing, const response& incoming)
{
    bool connection = false;
    for (const auto& field : incoming.headers)
    {
        if (iequals(field.name, "Connection"))
        {
            visit_tokens(field.value, [&](auto token) { connection = connection || iequals(token, "upgrade"); });
        }
    }
    const auto protocol = outgoing.header("Upgrade");
    if (!connection || incoming.close || !single_field(incoming.headers, "Upgrade")
        || !iequals(incoming.header("Upgrade"), protocol))
    {
        throw protocol_error("invalid HTTP/1.1 Upgrade selection");
    }
    if (!iequals(protocol, "websocket"))
    {
        return;
    }
    const auto selected = incoming.header("Sec-WebSocket-Protocol");
    if (!single_field(incoming.headers, "Sec-WebSocket-Accept")
        || incoming.header("Sec-WebSocket-Accept") != websocket_accept(outgoing.header("Sec-WebSocket-Key"))
        || (incoming.headers.contains("Sec-WebSocket-Protocol")
            && (selected.empty() || !single_field(incoming.headers, "Sec-WebSocket-Protocol")
                || !std::ranges::any_of(
                    outgoing.headers,
                    [&](const auto& field)
                    {
                        return iequals(field.name, "Sec-WebSocket-Protocol")
                               && valid_websocket_protocol(field.value, selected);
                    }
                )))
        || (incoming.headers.contains("Sec-WebSocket-Extensions")
            && outgoing.header("Sec-WebSocket-Extensions").empty()))
    {
        throw protocol_error("invalid WebSocket Upgrade response");
    }
}
} // namespace

template <class Transport>
task<upgrade_result> basic_connection<Transport>::request_upgrade(
    http::request outgoing,
    response_head_handler informational
)
{
    if (!valid_upgrade_offer(outgoing))
    {
        throw std::invalid_argument("invalid HTTP/1.1 Upgrade offer");
    }
    upgrade_result result;
    co_await client_access::send_impl(
        *this,
        outgoing,
        result.response,
        nullptr,
        informational,
        nullptr,
        nullptr,
        &result.tunnel
    );
    co_return result;
}

template <class Transport>
task<response> basic_connection<Transport>::request_streamed(http::request outgoing, http::request_stream body)
{
    if (!body.receive)
    {
        if (body.upload || body.content_length || body.trailers)
        {
            throw std::invalid_argument("HTTP/1 streaming requires a response handler");
        }
        co_return co_await request(std::move(outgoing), std::move(body.informational));
    }
    outgoing.chunked = !body.content_length && (body.upload || body.trailers);
    response result;
    co_await client_access::send_impl(*this, outgoing, result, nullptr, body.informational, nullptr, &body);
    co_return result;
}

template <class Transport>
task<void> client_access::send_impl(
    basic_connection<Transport>& client,
    const http::request& outgoing,
    response& incoming,
    bool* response_started,
    const response_head_handler& informational,
    forwarded_head* forwarded,
    http::request_stream* streaming,
    std::optional<http::tunnel>* upgrade,
    gateway_send gateway
)
{
    if (io_context::current() != &client.stream_.context())
    {
        throw std::logic_error("HTTP client exchange must execute on its owning io_context");
    }
    if (client.busy_)
    {
        throw std::logic_error("HTTP client permits one exchange at a time");
    }
    if (!client.is_open())
    {
        throw std::logic_error("HTTP client connection is closed");
    }
    // Validation precedes any bytes or busy state; callers may repair local input.
    std::optional<client_flow> flow;
    bool uploaded = outgoing.body.empty() && !outgoing.chunked;
    if (streaming)
    {
        if (!outgoing.body.empty() || !outgoing.trailers.empty() || !streaming->receive
            || (streaming->content_length && streaming->trailers)
            || (!streaming->upload && streaming->content_length.value_or(0))
            || (client.bounds_.max_streamed_body_bytes
                && streaming->content_length > client.bounds_.max_streamed_body_bytes))
        {
            throw std::invalid_argument("invalid HTTP/1 streaming upload");
        }
        flow.emplace(client_flow{*streaming, gateway.body});
        uploaded = !streaming->upload && !streaming->trailers;
    }
    // A transport that cannot overlap a read and a write gets the whole request before the response is read.
    bool sequential = false;
    if constexpr (requires {
                      { client.stream_.supports_concurrent_io() } noexcept -> std::same_as<bool>;
                  })
    {
        sequential = !client.stream_.supports_concurrent_io();
    }
    std::string encoded;
    // A reusable connection has no unread response bytes. Lend its storage to the encoder
    // without exposing a partially encoded invalid request to the next exchange.
    encoded.swap(client.pending_);
    if (upgrade && sequential)
    {
        throw std::invalid_argument("HTTP Upgrade requires a full-duplex stream");
    }
    const auto body = encode_request(
        outgoing,
        encoded,
        upgrade != nullptr,
        gather_body<Transport>,
        forwarded != nullptr,
        streaming,
        gateway.omit_keep_alive
    );
    client.busy_ = true;

    struct reset
    {
        bool& value;

        explicit reset(bool& flag) noexcept
            : value(flag)
        {
        }

        reset(const reset&) = delete;
        reset& operator=(const reset&) = delete;

        ~reset()
        {
            value = false;
        }
    } guard{client.busy_};

    // An application stream need not observe task cancellation: the caller's cancellation closes it.
    const auto caller = co_await this_task::cancellation();
    io_context::cancellation_handle closing;
    try
    {
        check_http_protocol(client.stream_);
        if constexpr (std::is_same_v<Transport, any_stream>)
        {
            closing = client.stream_.context().on_cancel(caller, [&client](std::error_code) { client.close(); });
        }
        if (flow)
        {
            co_await client.stream_.write_all(pace::as_bytes(encoded));
            co_await stream_exchange(
                client.stream_,
                incoming,
                client.pending_,
                client.read_window_,
                client.bounds_,
                outgoing.method,
                uploaded,
                sequential,
                response_started,
                *flow
            );
            caller.throw_if_cancelled();
            if (!uploaded || !flow->complete)
            {
                incoming.close = true;
                client.close();
                co_return;
            }
        }
        else
        {
            if (uploaded || sequential)
            {
                // Only TCP sends a separate body view, and TCP is never sequential.
                co_await client.stream_.write_all(pace::as_bytes(encoded));
                uploaded = true;
                if (encoded.capacity() <= max_coalesced_response_body)
                {
                    // Return the receive buffer without retaining extra space for a large request head.
                    encoded.clear();
                    client.pending_.swap(encoded);
                }
            }
            co_await (
                uploaded ? read_response(
                               client.stream_,
                               incoming,
                               client.pending_,
                               client.bounds_,
                               outgoing.method,
                               upgrade != nullptr,
                               response_started,
                               informational,
                               &client.read_window_,
                               forwarded
                           )
                         : exchange_upload(
                               client.stream_,
                               incoming,
                               encoded,
                               body,
                               client.pending_,
                               client.read_window_,
                               client.bounds_,
                               outgoing.method,
                               uploaded,
                               response_started,
                               informational
                           )
            );
        }
        if (upgrade && incoming.status == 101)
        {
            caller.throw_if_cancelled();
            validate_switch(outgoing, incoming);
            client.reusable_ = false;
            upgrade->emplace(
                http::tunnel::own(owned_connection<Transport>(std::move(client.stream_), std::move(client.pending_)))
            );
            co_return;
        }
        // A duplex upload holds its encoded head until the sender and reader have both finished.
        if (client.pending_.empty() && encoded.capacity() > client.pending_.capacity()
            && encoded.capacity() <= max_coalesced_response_body)
        {
            encoded.clear();
            encoded.swap(client.pending_);
        }
        const bool surplus = !client.pending_.empty();
        if (!surplus && uploaded && !incoming.close && outgoing.keep_alive)
        {
            co_return;
        }
        incoming.close = true;
        if (surplus || (!uploaded && !std::is_same_v<Transport, tcp::stream>))
        {
            // Surplus bytes belong to no request. A cancelled TLS write may also have left a partial record.
            client.close();
            co_return;
        }
        client.reusable_ = false;
        if (uploaded && client.options_.close_policy == client_close_policy::graceful)
        {
            co_await client.stream_.close_gracefully(client.options_.close_linger);
        }
        else
        {
            // Framing is complete. Attempt this endpoint's FIN/close_notify
            // without waiting for the peer. Teardown must not invalidate the
            // complete HTTP message already collected.
            try
            {
                co_await client.stream_.close_gracefully(std::chrono::milliseconds::zero());
            }
            catch (const std::system_error& error)
            {
                client.stream_.close();
                if (error.code() == std::errc::operation_canceled || client.stream_.context().stopped())
                {
                    throw;
                }
            }
        }
        co_return;
    }
    catch (const parse_failure& error)
    {
        client.close();
        throw protocol_error(
            error.status == 413 || error.status == 431 ? std::errc::message_size : std::errc::protocol_error,
            "invalid or oversized HTTP response (" + std::to_string(error.status) + ")"
        );
    }
    catch (...)
    {
        client.close();
        if constexpr (std::is_same_v<Transport, any_stream>)
        {
            // A stream closed by the caller's cancellation reports operation_canceled; report the caller's reason.
            if (const auto reason = caller.error())
            {
                throw std::system_error(reason);
            }
        }
        throw;
    }
}

task<response> request_upgrade(
    tcp::stream& stream,
    const http::request& outgoing,
    std::string& pending,
    limits bounds,
    const response_head_handler& informational
)
{
    return exchange_upgrade(stream, outgoing, pending, bounds, informational);
}
#ifdef PACE_HAS_TLS
task<response> request_upgrade(
    tls::stream& stream,
    const http::request& outgoing,
    std::string& pending,
    limits bounds,
    const response_head_handler& informational
)
{
    return exchange_upgrade(stream, outgoing, pending, bounds, informational);
}
#endif

template class basic_connection<tcp::stream>;
template task<void> client_access::send_impl(
    basic_connection<tcp::stream>&,
    const http::request&,
    response&,
    bool*,
    const response_head_handler&,
    forwarded_head*,
    http::request_stream*,
    std::optional<http::tunnel>*,
    gateway_send
);
template class basic_connection<any_stream>;
template task<void> client_access::send_impl(
    basic_connection<any_stream>&,
    const http::request&,
    response&,
    bool*,
    const response_head_handler&,
    forwarded_head*,
    http::request_stream*,
    std::optional<http::tunnel>*,
    gateway_send
);
#ifdef PACE_HAS_PROXY
template class basic_connection<proxy::stream>;
template task<void> client_access::send_impl(
    basic_connection<proxy::stream>&,
    const http::request&,
    response&,
    bool*,
    const response_head_handler&,
    forwarded_head*,
    http::request_stream*,
    std::optional<http::tunnel>*,
    gateway_send
);
#endif

#ifdef PACE_HAS_TLS
namespace
{
// The 0-RTT form of the TLS endpoint exchange: owns a copy of the configuration, which the retries change.
task<response> fetch_early(
    io_context& io,
    tcp::endpoint endpoint,
    tls::config configuration,
    std::string peer_name,
    request outgoing,
    limits bounds,
    client_options options
)
{
    configuration.alpn = {"http/1.1"};
    default_host(outgoing, peer_name, endpoint.port, 443);
    outgoing.keep_alive = false;
    std::string encoded;
    encode_request(outgoing, encoded);
    const bool eligible =
        early_method(outgoing.method) && configuration.resume && configuration.resume->alpn() == "http/1.1";
    bool ech_retried = false;
    bool retry_ordinary = !eligible;
    for (;;)
    {
        tcp::stream socket(io);
        co_await socket.connect(endpoint);
        if (retry_ordinary)
        {
            configuration.max_early_data = 0;
        }
        tls::stream stream(std::move(socket), configuration, tls::role::client);
        const auto early = pace::as_bytes(encoded);
        bool accepted;
        try
        {
            accepted = co_await stream.handshake_with_early_data(
                peer_name,
                configuration.max_early_data ? early : std::span<const std::byte>{}
            );
        }
        catch (const tls::ech_retry_error& retry)
        {
            if (ech_retried || retry.retry_configs().empty())
            {
                throw;
            }
            ech_retried = retry_ordinary = true;
            configuration.ech_configs = retry.retry_configs();
            configuration.resume.reset();
            continue;
        }
        if (!accepted)
        {
            co_await stream.write_all(pace::as_bytes(encoded));
        }
        std::string pending;
        response result;
        try
        {
            co_await read_response(stream, result, pending, bounds, outgoing.method);
        }
        catch (const parse_failure& error)
        {
            throw protocol_error(
                error.status == 413 || error.status == 431 ? std::errc::message_size : std::errc::protocol_error,
                "invalid HTTP response (" + std::to_string(error.status) + ")"
            );
        }
        try
        {
            if (options.close_policy == client_close_policy::graceful)
            {
                co_await stream.close_gracefully(options.close_linger);
            }
            else
            {
                co_await stream.shutdown_write();
            }
        }
        catch (const std::system_error& e)
        {
            if (e.code() == std::errc::operation_canceled)
            {
                throw;
            }
        }
        retry_ordinary = true;
        if (!accepted || result.status != 425 || !outgoing.header("Early-Data").empty())
        {
            result.close = true;
            co_return result;
        }
    }
}
} // namespace
#endif

namespace
{
task<void> run_tcp_connection(
    tcp::stream stream,
    handler handle,
    server_options options,
    std::string pre_read = {},
    deadline first_head = {},
    drain_signal* drain = nullptr
)
{
    validate_options(options);
    stream.set_no_delay();
    co_await process_connection(stream, handle, options, std::move(pre_read), first_head, drain);
}

// A listener keeps its immutable configuration through the group join.
// Copy the handler and any stateful callbacks for each accepted connection.
template <class Options>
task<void> serve_tcp_connection(
    tcp::stream stream,
    handler handle,
    Options options,
    [[maybe_unused]] gateway::connection_slot slot,
    std::chrono::steady_clock::time_point accepted,
    socket_cancellations& shared,
    group_access::isolated_root lifetime
)
{
    try
    {
        lifetime.check();
        stream.set_no_delay();
        co_await process_connection(stream, handle, options, {}, {}, nullptr, nullptr, accepted, &shared);
    }
    catch (...) // NOLINT(bugprone-empty-catch): isolate failures on an accepted connection
    {
        // A transport error or a misconfigured connection belongs to this client; the listener keeps serving.
    }
}

void launch_connection(
    task_group& group,
    tcp::stream stream,
    const handler& handle,
    const server_options& options,
    gateway::connection_slot slot,
    std::chrono::steady_clock::time_point accepted,
    socket_cancellations& shared
)
{
    const auto launch = [&](const auto& configuration)
    {
        auto work = serve_tcp_connection(
            std::move(stream),
            handle,
            configuration,
            std::move(slot),
            accepted,
            shared,
            group_access::isolated_root(group)
        );
        this_context().spawn(task_access::bind(std::move(work), group.token()));
    };
    if (options.admit || options.on_error)
    {
        launch(options);
    }
    else
    {
        launch(std::cref(options));
    }
}
} // namespace

task<void> serve_tcp_worker(
    tcp::listener* listener,
    handler handle,
    server_options options,
    gateway::worker_balance* balance,
    std::size_t worker
)
{
    co_await serve_group(
        [&](task_group& group) -> task<void>
        {
            validate_options(options);
            auto& shared = socket_cancellations::attach(group);
            if (!listener)
            {
                while (auto item = co_await balance->inbox[worker].receive())
                {
                    launch_connection(
                        group,
                        std::move(item->socket).take(this_context()),
                        handle,
                        options,
                        std::move(item->slot),
                        item->position.idle_since,
                        shared
                    );
                }
                co_return;
            }
            for (;;)
            {
                try
                {
                    auto socket = co_await listener->accept();
                    gateway::connection_slot slot;
                    const auto accepted = balance && (options.header_timeout || options.request_timeout)
                                              ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
                    if (!balance || !balance->handoff(worker, socket, {}, slot, accepted))
                    {
                        launch_connection(group, std::move(socket), handle, options, std::move(slot), accepted, shared);
                    }
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor)
                    {
                        co_return;
                    }
                    throw;
                }
            }
        }
    );
}

task<void> serve_connection(tcp::stream stream, handler handle, server_options options)
{
    return run_tcp_connection(std::move(stream), std::move(handle), std::move(options));
}

task<void> serve_connection(
    tcp::stream stream,
    handler handle,
    server_options options,
    std::span<const std::byte> pre_read
)
{
    return run_tcp_connection(
        std::move(stream),
        std::move(handle),
        std::move(options),
        std::string(as_string_view(pre_read))
    );
}

struct gateway_connections::prepared : session_settings<handler>
{
    prepared(gateway_connections& group, io_context& io)
        : session_settings<handler>{group.handle, group.options, group.drain, &group.sockets}
    {
        initialize(io, group.sockets.parent);
    }
};

gateway_connections& gateway_connections::attach(
    task_group& group,
    const http::handler& handle,
    const server_options& options,
    drain_signal* drain
)
{
    return *group.own(
        std::make_unique<gateway_connections>(socket_cancellations::attach(group), handle, options, drain)
    );
}

void start_prefixed_http1(
    tcp::stream&& stream,
    std::string&& pre_read,
    deadline first_head,
    gateway_connections& group,
    gateway::connection_slot&& slot,
    group_access::isolated_root&& lifetime,
    const gateway_worker& worker,
    gateway::keep_alive_position position
)
{
    // Other protocols share this port. Prepare the handler and its ticker only
    // after this group accepts its first ordinary HTTP/1 session.
    if (!group.settings)
    {
        validate_options(group.options);
        group.settings = std::make_shared<gateway_connections::prepared>(group, stream.context());
    }
    accepted_root root{std::move(lifetime), std::move(slot), worker, position};
    const auto start = [&](auto posted)
    {
        auto work = run_session<decltype(posted)::value, tcp::stream, handler>(
            std::move(stream),
            *group.settings,
            std::move(pre_read),
            first_head,
            std::move(root)
        );
        scheduler_access::start_inline(this_context(), task_access::bind(std::move(work), group.sockets.parent));
    };
#if defined(__linux__)
    if (tcp::read_hint::completion(stream))
    {
        start(std::true_type{});
        return;
    }
#endif
    start(std::false_type{});
}

task<void> serve_prefixed_http1(
    tcp::stream& stream,
    const handler& handle,
    const server_options& options,
    std::string pre_read,
    deadline first_head,
    drain_signal* drain,
    gateway::keep_alive_transfer* transfer,
    socket_cancellations* shared
)
{
    // A stateful admission callback still gets its own per-connection copy.
    if (options.admit)
    {
        return run_tcp_connection(std::move(stream), handle, options, std::move(pre_read), first_head, drain);
    }
    validate_options(options);
    stream.set_no_delay();
    return process_connection(stream, handle, options, std::move(pre_read), first_head, drain, transfer, {}, shared);
}

task<void> serve(io_context& io, tcp::endpoint endpoint, handler handle, server_options options)
{
    tcp::listener listener(io, std::move(endpoint));
    co_await serve(listener, std::move(handle), std::move(options));
}

task<void> serve(tcp::listener& listener, handler handle, server_options options)
{
    return serve_tcp_worker(&listener, std::move(handle), std::move(options), nullptr, 0);
}

task<response> async_fetch(
    io_context& io,
    tcp::endpoint endpoint,
    request outgoing,
    limits bounds,
    client_options options
)
{
    validate_call_options(options);
    default_host(outgoing, endpoint.address, endpoint.port, 80);
    outgoing.keep_alive = false;
#ifdef PACE_HAS_PROXY
    if (options.proxy)
    {
        auto transport =
            co_await tcp::connect(std::move(endpoint), {.proxy = *options.proxy, .client = {.context = &io}});
        basic_connection<proxy::stream> client(std::move(transport), bounds, options);
        co_return co_await client.request(std::move(outgoing));
    }
#endif
    tcp::stream stream(io);
    co_await stream.connect(std::move(endpoint));
    connection client(std::move(stream), bounds, options);
    co_return co_await client.request(std::move(outgoing));
}

task<response> async_get(
    io_context& io,
    tcp::endpoint endpoint,
    std::string target,
    limits bounds,
    client_options options
)
{
    request outgoing{.method = "GET", .target = std::move(target), .version = "HTTP/1.1", .body = {}};
    co_return co_await async_fetch(io, std::move(endpoint), std::move(outgoing), bounds, options);
}

#ifdef PACE_HAS_TLS
template class basic_connection<tls::stream>;
template task<void> client_access::send_impl(
    basic_connection<tls::stream>&,
    const http::request&,
    response&,
    bool*,
    const response_head_handler&,
    forwarded_head*,
    http::request_stream*,
    std::optional<http::tunnel>*,
    gateway_send
);

namespace
{
task<void> run_tls_connection(
    tls::stream stream,
    handler handle,
    server_options options,
    deadline first_head = {},
    drain_signal* drain = nullptr
)
{
    validate_options(options);
    check_http_protocol(stream);
    if (tls::detail::driver::tcp_transport(stream))
    {
        stream.set_no_delay();
    }
    http1_tls_stream secured(std::move(stream));
    co_await process_connection(secured, handle, options, {}, first_head, drain);
}

task<void> serve_tls_connection(
    tls::stream stream,
    handler handle,
    server_options options,
    deadline first_head = {},
    drain_signal* drain = nullptr
)
{
    try
    {
        co_await run_tls_connection(std::move(stream), std::move(handle), std::move(options), first_head, drain);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed connection ends only itself
    {
        // A TLS, transport or ALPN failure is per connection; the listener keeps serving.
    }
}

task<void> handshake_and_serve(tls::stream stream, handler handle, server_options options)
{
    try
    {
        co_await stream.handshake();
        co_await serve_tls_connection(std::move(stream), std::move(handle), std::move(options));
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a bad TLS peer only ends its connection
    {
        // A bad TLS peer must not stop the listener.
    }
}

task<void> serve_tls(tcp::listener& listener, const tls::config& configuration, handler handle, server_options options)
{
    co_await serve_group(
        [&](task_group& group) -> task<void>
        {
            validate_options(options);
            for (;;)
            {
                try
                {
                    tls::stream stream(co_await listener.accept(), configuration);
                    (void)group.spawn(handshake_and_serve(std::move(stream), handle, options));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor)
                    {
                        co_return;
                    }
                    throw;
                }
            }
        }
    );
}

} // namespace

task<void> serve_gateway_http1(
    tls::stream stream,
    handler handle,
    server_options options,
    deadline first_head,
    drain_signal* drain
)
{
    return serve_tls_connection(std::move(stream), std::move(handle), std::move(options), first_head, drain);
}

task<void> serve_connection(tls::stream stream, handler handle, server_options options)
{
    return run_tls_connection(std::move(stream), std::move(handle), std::move(options));
}

task<void> serve(tcp::listener& listener, const tls::config& configuration, handler handle, server_options options)
{
    return serve_tls(listener, configuration, std::move(handle), std::move(options));
}

task<response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    request outgoing,
    limits bounds,
    client_options options
)
{
    validate_call_options(options);
#ifdef PACE_HAS_PROXY
    const bool proxied = options.proxy != nullptr;
#else
    const bool proxied = false;
#endif
    if (configuration.max_early_data != 0 && !proxied)
    {
        co_return co_await fetch_early(
            io,
            std::move(endpoint),
            configuration,
            std::move(peer_name),
            std::move(outgoing),
            bounds,
            options
        );
    }
    default_host(outgoing, peer_name, endpoint.port, 443);
    outgoing.keep_alive = false;
#ifdef PACE_HAS_PROXY
    if (options.proxy)
    {
        auto transport = co_await tls::connect(
            std::move(endpoint),
            std::move(peer_name),
            {.proxy = *options.proxy, .client = {.context = &io, .tls = &configuration}}
        );
        secure_connection client(std::move(transport), bounds, options);
        co_return co_await client.request(std::move(outgoing));
    }
#endif
    tls::stream stream(io, configuration);
    co_await stream.connect(std::move(endpoint), std::move(peer_name));
    secure_connection client(std::move(stream), bounds, options);
    co_return co_await client.request(std::move(outgoing));
}

task<response> async_get(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    std::string target,
    limits bounds,
    client_options options
)
{
    request outgoing{.method = "GET", .target = std::move(target), .version = "HTTP/1.1", .body = {}};
    co_return co_await async_fetch(
        io,
        configuration,
        std::move(endpoint),
        std::move(peer_name),
        std::move(outgoing),
        bounds,
        options
    );
}
#endif
} // namespace pace::http1
