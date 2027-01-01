#include <pace/websocket/http3.hpp>
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
#include <pace/runtime/channel.hpp>
#include <pace/websocket/http2.hpp>
#endif
#include <pace/net/relay.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/websocket/stream.hpp>
#include <pace/websocket/tunneled.hpp>
#include "http/multiplex_fields.hpp"
#include "net/client_operation.hpp"
#include "net/gather_write.hpp"
#include "net/read_storage.hpp"
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "runtime/active_context.hpp"
#include "runtime/inline.hpp"
#include "runtime/profiling.hpp"
#include "runtime/random_bytes.hpp"
#include "runtime/reactor_signal.hpp"
#include "runtime/resource_limits.hpp"
#include "runtime/socket_io.hpp"
#include "runtime/utf8.hpp"
#include "websocket/buffer_access.hpp"
#include "websocket/upgrade.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <variant>

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/uio.h>
#endif
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define PACE_WEBSOCKET_SSE2
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define PACE_WEBSOCKET_NEON
#endif

namespace pace::websocket
{
namespace
{
// Adaptive read-ahead grows in input_step units to hold one whole data frame with its header.
constexpr std::size_t input_step = 4096;
constexpr std::size_t largest_input = std::size_t{68} * 1024;
constexpr std::size_t largest_frame_header = 14;
// From this payload size an unmasked TCP frame can use a gathered write on POSIX.
// Keep individually staged frames below that threshold on every transport.
constexpr std::size_t gather_payload = 1024;
// From this payload size an unfragmented binary frame that is whole in the read-ahead can become the message's
// storage (moved to the buffer's front as it is unmasked), with the spare message buffer as the next read-ahead,
// instead of the payload being copied out.
constexpr std::size_t adopt_payload = 4096;
// What a direct TCP read yields when the socket had no data after a readiness wait: the caller reads again.
constexpr std::size_t no_input = std::numeric_limits<std::size_t>::max();

std::string_view payload_view(const message& value) noexcept
{
    return std::visit(
        [](const auto& data) { return std::string_view(reinterpret_cast<const char*>(data.data()), data.size()); },
        value.payload
    );
}

// Appends one frame payload of `total` bytes to `data` and returns where it starts. The first `ready` bytes
// are copied from `bytes`; the caller reads the rest.
template <class Container>
char* append_payload(Container& data, const char* bytes, std::size_t ready, std::size_t total)
{
    const auto start = data.size();
    const auto* first = reinterpret_cast<decltype(std::as_const(data).data())>(bytes);
    // An exact reserve for every fragment would copy the message once per frame; grow geometrically instead.
    if (start + total > data.capacity())
    {
        data.reserve(std::max(start + total, 2 * data.capacity()));
    }
    if constexpr (std::is_same_v<Container, std::string>)
    {
        data.append(first, ready);
    }
    else
    {
        data.insert(data.end(), first, first + ready);
    }
    if (ready < total)
    {
        data.resize(start + total);
    }
    return reinterpret_cast<char*>(data.data()) + start;
}

// XOR with the four-byte masking key (RFC 6455 section 5.3) into a separate slot or the same buffer.
// If the ranges overlap, the destination must start at or before the source. Each step loads its
// bytes before it stores any, so that later steps can still read the original payload.
void mask_move(char* to, const char* from, std::size_t size, const char* key) noexcept
{
    std::uint32_t quad;
    std::memcpy(&quad, key, sizeof(quad));
    std::size_t offset = 0;
#if defined(PACE_WEBSOCKET_SSE2)
    const auto mask = _mm_set1_epi32(static_cast<int>(quad));
    for (; size - offset >= 64; offset += 64)
    {
        const auto* source = reinterpret_cast<const __m128i*>(from + offset);
        const auto a = _mm_loadu_si128(source);
        const auto b = _mm_loadu_si128(source + 1);
        const auto c = _mm_loadu_si128(source + 2);
        const auto d = _mm_loadu_si128(source + 3);
        auto* target = reinterpret_cast<__m128i*>(to + offset);
        _mm_storeu_si128(target, _mm_xor_si128(a, mask));
        _mm_storeu_si128(target + 1, _mm_xor_si128(b, mask));
        _mm_storeu_si128(target + 2, _mm_xor_si128(c, mask));
        _mm_storeu_si128(target + 3, _mm_xor_si128(d, mask));
    }
#elif defined(PACE_WEBSOCKET_NEON)
    std::array<std::uint8_t, 16> pattern{};
    for (std::size_t i = 0; i < pattern.size(); ++i)
    {
        pattern[i] = static_cast<std::uint8_t>(key[i % 4]);
    }
    const auto mask = vld1q_u8(pattern.data());
    for (; size - offset >= 64; offset += 64)
    {
        const auto* source = reinterpret_cast<const std::uint8_t*>(from + offset);
        const auto a = vld1q_u8(source);
        const auto b = vld1q_u8(source + 16);
        const auto c = vld1q_u8(source + 32);
        const auto d = vld1q_u8(source + 48);
        auto* target = reinterpret_cast<std::uint8_t*>(to + offset);
        vst1q_u8(target, veorq_u8(a, mask));
        vst1q_u8(target + 16, veorq_u8(b, mask));
        vst1q_u8(target + 32, veorq_u8(c, mask));
        vst1q_u8(target + 48, veorq_u8(d, mask));
    }
#endif
    // The key repeated twice in a word has the same byte sequence in either byte order.
    const auto mask8 = (std::uint64_t{quad} << 32) | quad;
    for (; size - offset >= sizeof(mask8); offset += sizeof(mask8))
    {
        std::uint64_t word;
        std::memcpy(&word, from + offset, sizeof(word));
        word ^= mask8;
        std::memcpy(to + offset, &word, sizeof(word));
    }
    if (size - offset >= sizeof(quad))
    {
        std::uint32_t word;
        std::memcpy(&word, from + offset, sizeof(word));
        word ^= quad;
        std::memcpy(to + offset, &word, sizeof(word));
        offset += sizeof(word);
    }
    if (size - offset >= 2)
    {
        // The preceding words are all multiples of the four-byte key.
        // Keep the final two-byte load in bounds even for in-place masking.
        std::uint16_t word;
        std::uint16_t mask2;
        std::memcpy(&word, from + offset, sizeof(word));
        std::memcpy(&mask2, key, sizeof(mask2));
        word ^= mask2;
        std::memcpy(to + offset, &word, sizeof(word));
        offset += 2;
    }
    if (offset < size)
    {
        to[offset] = static_cast<char>(from[offset] ^ key[offset % 4]);
    }
}

void apply_mask(char* bytes, std::size_t size, const char* key) noexcept
{
    mask_move(bytes, bytes, size, key);
}

#ifndef _WIN32
// tcp::stream::read_some without its coroutine frame: a recv when the socket may hold data, otherwise a
// readiness wait in the awaiting frame and a recv after it. A recv that finds no data after the wait yields
// no_input. With a completion backend (io_uring) it awaits read_some itself.
struct direct_read
{
    tcp::stream* socket;
    // The reader's flag: whether its last read filled the buffer, so that the socket may hold more.
    bool& ready;
    std::span<std::byte> bytes;
    std::size_t count = 0;
    pace::detail::error_slot error{};
    const char* failed = nullptr;
    std::optional<net::socket_wait> wait{};
    std::optional<task<std::size_t>::awaiter> child{};

    template <class Source>
    direct_read(Source& source, bool& may_read, std::span<std::byte> storage)
        : socket(relay_access::forwarded_socket(source, true))
        , ready(may_read)
        , bytes(storage)
    {
        if (!socket)
        {
            child.emplace(source.read_some(bytes).release());
        }
    }

    bool await_ready()
    {
        if (child)
        {
            return false;
        }
        if (socket_completion_access::enabled(socket->context(), false))
        {
            child.emplace(socket->read_some(bytes).release());
            return false;
        }
        return ready && receive_once();
    }

    template <class P>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<P> waiting)
    {
        if (child)
        {
            return child->await_suspend(waiting);
        }
        wait.emplace(socket->context(), socket->native_handle(), false);
        if (wait->await_ready() || !wait->await_suspend(waiting))
        {
            return waiting;
        }
        return std::noop_coroutine();
    }

    std::size_t await_resume()
    {
        if (child)
        {
            return child->await_resume();
        }
        if (wait)
        {
            if (auto reason = wait->await_resume())
            {
                throw std::system_error(reason.code(), "TCP read_some");
            }
            if (!receive_once())
            {
                return no_input;
            }
        }
        if (failed)
        {
            throw std::system_error(error.code(), failed);
        }
        return count;
    }

    // One recv, as tcp::stream::read_some makes it. False when the socket has no data yet.
    bool receive_once()
    {
        const auto capacity = static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX));
        for (;;)
        {
            if (auto state = net::socket_state(socket->context(), socket->native_handle()))
            {
                error = state;
                failed = "TCP read_some";
                return true;
            }
            const auto received = profiling::measure(
                profiling::stage::recv,
                [&] { return ::recv(socket->native_handle(), bytes.data(), static_cast<std::size_t>(capacity), 0); }
            );
            if (received >= 0)
            {
                count = static_cast<std::size_t>(received);
                ready = std::cmp_equal(received, capacity);
                return true;
            }
            const auto code = net::last_socket_error();
            if (net::interrupted(code))
            {
                continue;
            }
            if (net::would_block(code))
            {
                ready = false;
                return false;
            }
            error = net::socket_error_code(code);
            failed = "recv";
            return true;
        }
    }
};

// tcp::stream::write_all (or gather_write::send) of one encoded frame without its coroutine frame when one send
// takes every byte, as it does whenever the socket has room. Otherwise, and with a completion backend, the
// transport writes the rest.
struct direct_write
{
    tcp::stream* socket;
    std::span<const std::byte> head;
    std::span<const std::byte> tail;
    std::optional<task<void>::awaiter> rest{};

    template <class Sink>
    direct_write(
        Sink& sink,
        tcp::stream* plain,
        std::span<const std::byte> first,
        std::span<const std::byte> second = {}
    )
        : socket(plain)
        , head(first)
        , tail(second)
    {
        if (!socket)
        {
            rest.emplace(sink.write_all(head).release());
        }
    }

    bool await_ready()
    {
        if (rest)
        {
            return false;
        }
        if (!socket_completion_access::enabled(socket->context(), false) && send_once())
        {
            return true;
        }
        rest.emplace((tail.empty() ? socket->write_all(head) : tcp::gather_write::send(*socket, head, tail)).release());
        return false;
    }

    // Runs only after await_ready returned false, which set `rest`.
    template <class P>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<P> waiting)
    {
        return rest->await_suspend(waiting); // NOLINT(bugprone-unchecked-optional-access): set by await_ready
    }

    void await_resume()
    {
        if (rest)
        {
            rest->await_resume();
        }
    }

    // One send or sendmsg of the remaining bytes, as tcp::stream::write_all makes it; true when it took all of
    // them. Advances past the bytes it took.
    bool send_once()
    {
        if (auto error = net::socket_state(socket->context(), socket->native_handle()))
        {
            throw std::system_error(error.code(), "TCP write_all");
        }
#if defined(MSG_NOSIGNAL)
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        for (;;)
        {
            const auto sent = profiling::measure(
                profiling::stage::send,
                [&]
                {
                    if (tail.empty())
                    {
                        return ::send(socket->native_handle(), head.data(), head.size(), flags);
                    }
                    // Socket send APIs borrow read-only storage.
                    std::array<iovec, 2> vectors{
                        iovec{const_cast<std::byte*>(head.data()), head.size()},
                        iovec{const_cast<std::byte*>(tail.data()), tail.size()}
                    };
                    msghdr message{};
                    message.msg_iov = vectors.data();
                    message.msg_iovlen = vectors.size();
                    return ::sendmsg(socket->native_handle(), &message, flags);
                }
            );
            if (sent > 0)
            {
                const auto count = static_cast<std::size_t>(sent);
                if (count >= head.size())
                {
                    tail = tail.subspan(count - head.size());
                    head = {};
                }
                else
                {
                    head = head.subspan(count);
                }
                return head.empty() && tail.empty();
            }
            const auto code = net::last_socket_error();
            if (sent < 0 && net::interrupted(code))
            {
                continue;
            }
            if (sent < 0 && !net::would_block(code))
            {
                throw std::system_error(net::socket_error_code(code), "send");
            }
            return false;
        }
    }
};
#endif

// The awaiting task's cancellation token, by reference into its promise; never suspends. The direct reads and
// writes check it before each operation, as awaiting tcp::stream's own tasks does.
struct current_token
{
    const cancellation_token* token = nullptr;

    bool await_ready() const noexcept
    {
        return false;
    }

    template <class P>
    bool await_suspend(std::coroutine_handle<P> waiting) noexcept
    {
        token = &waiting.promise().cancellation.get();
        return false;
    }

    const cancellation_token& await_resume() const noexcept
    {
        return *token;
    }
};

[[noreturn]] void invalid(const char* text, std::uint16_t code = 1002)
{
    throw protocol_error(code, text);
}

using ascii::iequals;

std::string_view trim(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
    {
        value.remove_suffix(1);
    }
    return value;
}

bool token(std::string_view value)
{
    return !value.empty()
           && std::all_of(
               value.begin(),
               value.end(),
               [](unsigned char c)
               {
                   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                          || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
               }
           );
}

bool clean(std::string_view value, bool whitespace = false)
{
    return std::all_of(
        value.begin(),
        value.end(),
        [whitespace](unsigned char c)
        { return (c >= (whitespace ? 0x20 : 0x21) && c != 0x7f) || (whitespace && c == '\t'); }
    );
}

template <class Visitor>
void visit_tokens(std::string_view list, Visitor visit)
{
    if (list.empty())
    {
        return;
    }
    while (true)
    {
        const auto comma = list.find(',');
        const auto item = trim(list.substr(0, comma));
        if (!token(item))
        {
            invalid("invalid upgrade token list");
        }
        visit(item);
        if (comma == std::string_view::npos)
        {
            return;
        }
        list.remove_prefix(comma + 1);
    }
}

std::vector<std::string> tokens(std::string_view list)
{
    std::vector<std::string> result;
    visit_tokens(list, [&](std::string_view item) { result.emplace_back(item); });
    return result;
}

bool contains_ci(std::string_view list, std::string_view value)
{
    // Validate every token, including those following a match.
    bool found = false;
    visit_tokens(list, [&](std::string_view item) { found = found || iequals(item, value); });
    return found;
}

void validate_protocols(const std::vector<std::string>& protocols)
{
    for (std::size_t i = 0; i < protocols.size(); ++i)
    {
        if (!token(protocols[i]))
        {
            throw std::invalid_argument("invalid WebSocket subprotocol");
        }
        for (std::size_t n = 0; n < i; ++n)
        {
            if (protocols[n] == protocols[i])
            {
                throw std::invalid_argument("duplicate WebSocket subprotocol");
            }
        }
    }
}

bool valid_close_code(std::uint16_t code)
{
    return (code >= 3000 && code <= 4999)
           || (code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006);
}

std::string close_payload(std::uint16_t code, std::string_view reason)
{
    if (!valid_close_code(code) || reason.size() > 123 || !pace::detail::valid_utf8(reason))
    {
        throw std::invalid_argument("invalid WebSocket close code/reason");
    }
    std::string result{static_cast<char>(code >> 8), static_cast<char>(code)};
    result += reason;
    return result;
}

struct head
{
    std::string first;
    std::vector<std::pair<std::string, std::string>> fields;

    bool has(std::string_view key) const
    {
        return std::any_of(fields.begin(), fields.end(), [&](const auto& field) { return iequals(field.first, key); });
    }

    std::string get(std::string_view key, bool combine = false) const
    {
        std::string result;
        bool found = false;
        for (const auto& [name, value] : fields)
        {
            if (iequals(name, key))
            {
                if (found && !combine)
                {
                    invalid("duplicate WebSocket upgrade field");
                }
                if (found)
                {
                    result += ",";
                }
                result += value;
                found = true;
            }
        }
        return result;
    }
};

head parse_head(std::string_view bytes)
{
    head result;
    const auto line = bytes.find("\r\n");
    if (line == std::string_view::npos)
    {
        invalid("invalid WebSocket HTTP head");
    }
    result.first = bytes.substr(0, line);
    bytes.remove_prefix(line + 2);
    while (bytes != "\r\n")
    {
        const auto end = bytes.find("\r\n");
        if (end == std::string_view::npos || end == 0 || result.fields.size() >= 100)
        {
            invalid("invalid/oversized upgrade headers");
        }
        const auto field = bytes.substr(0, end);
        const auto colon = field.find(':');
        if (colon == std::string_view::npos || !token(field.substr(0, colon)) || !clean(field.substr(colon + 1), true))
        {
            invalid("invalid upgrade header syntax");
        }
        result.fields.emplace_back(field.substr(0, colon), trim(field.substr(colon + 1)));
        bytes.remove_prefix(end + 2);
    }
    const auto length = result.get("Content-Length");
    if ((result.has("Content-Length") && length != "0") || result.has("Transfer-Encoding"))
    {
        invalid("WebSocket upgrade must not carry an HTTP body");
    }
    return result;
}
} // namespace

namespace
{
class tunnel_cancelled : public std::system_error
{
public:
    tunnel_cancelled()
        : std::system_error(std::make_error_code(std::errc::operation_canceled))
    {
    }
};
} // namespace

// Either an HTTP/2 or HTTP/3 extended CONNECT stream (a body reader and a write function), or an HTTP/1.1
// connection that the server switched with a 101 response (an http::tunnel).
class tunnel_transport
{
    // Only extended CONNECT needs a separate cancellation source. A switched
    // HTTP/1 connection already inherits its caller's token and owns the socket.
    struct extended
    {
        http::body_reader* reader;
        std::function<task<void>(std::string_view)> write;
        std::function<void()> finish;
        bool* aborted;
        cancellation_source stop;
        std::string pending{};
        std::size_t offset = 0;
    };

public:
#if defined(__linux__)
    // A switched HTTP/1 handler and its borrowed socket are scoped to
    // accept_upgrade. Their unbound child tasks share the parent's token.
    // Keep one registration for that token, only while the session exists.
    class session_watch
    {
    public:
        explicit session_watch(const cancellation_token& parent)
            : parent_(parent)
        {
        }

        session_watch(const session_watch&) = delete;
        session_watch& operator=(const session_watch&) = delete;
        session_watch(session_watch&&) = delete;
        session_watch& operator=(session_watch&&) = delete;
        ~session_watch() = default;

        template <class Operation>
        struct posted
        {
            posted(session_watch* scope, Operation& work)
                : scope_(scope)
                , work_(work)
            {
            }

            posted(const posted&) = delete;
            posted& operator=(const posted&) = delete;
            posted(posted&&) = delete;
            posted& operator=(posted&&) = delete;

            ~posted()
            {
                if (slot_)
                {
                    *slot_ = nullptr;
                }
            }

            bool await_ready() const noexcept
            {
                return work_.await_ready();
            }

            template <class P>
            bool await_suspend(std::coroutine_handle<P> waiting)
            {
                // Explicit cancellation, timeouts and shields retain their own
                // registrations. Never cache the address of such a child token.
                const auto& token = waiting.promise().cancellation.get();
                if (!scope_ || &token != &scope_->parent_ || !token.can_be_cancelled())
                {
                    return work_.await_suspend(waiting);
                }
                auto& native = operation();
                if (auto error = token.error())
                {
                    native.result = {.error = error};
                    return false;
                }
                slot_ = scope_->arm(native);
                return work_.await_suspend(std::coroutine_handle<>{waiting});
            }

            auto await_resume() noexcept
            {
                return work_.await_resume();
            }

        private:
            socket_io& operation() const noexcept
            {
                if constexpr (std::is_same_v<Operation, socket_io>)
                {
                    return work_;
                }
                else
                {
                    return work_.operation;
                }
            }

            session_watch* scope_;
            Operation& work_;
            socket_io** slot_ = nullptr;
        };

    private:
        socket_io** arm(socket_io& operation)
        {
            if (!watching_)
            {
                registration_ = operation.context.on_cancel(
                    parent_,
                    [this](std::error_code reason)
                    {
                        if (reading_)
                        {
                            reading_->cancel(reason);
                        }
                        if (writing_)
                        {
                            writing_->cancel(reason);
                        }
                    }
                );
                watching_ = true;
            }
            // Both directions may be live, but each has its own exclusive TCP guard.
            auto& slot = operation.opcode == socket_opcode::receive ? reading_ : writing_;
            slot = &operation;
            return &slot;
        }

        const cancellation_token& parent_;
        socket_io* reading_ = nullptr;
        socket_io* writing_ = nullptr;
        bool watching_ = false;
        io_context::cancellation_handle registration_;
    };

    session_watch* session = nullptr;
#endif

    tunnel_transport(
        http::body_reader& reader,
        std::function<task<void>(std::string_view)> write,
        std::function<void()> finish,
        bool& aborted,
        std::string subprotocol,
        cancellation_token parent
    )
        : io_(&this_context())
        , channel_(
              extended{&reader, std::move(write), std::move(finish), &aborted, cancellation_source(parent.expires())}
          )
        , protocol_(std::move(subprotocol))
    {
        std::get<extended>(channel_).stop.link(std::move(parent));
    }

    tunnel_transport(http::tunnel upgraded, std::string subprotocol)
        : io_(&upgraded.context())
        , channel_(std::move(upgraded))
        , protocol_(std::move(subprotocol))
    {
    }

    io_context& context() const noexcept
    {
        return *io_;
    }

    bool is_open() const noexcept
    {
        return !closed_;
    }

    std::string take_protocol() noexcept
    {
        return std::move(protocol_);
    }

    void close() noexcept
    {
        if (!std::exchange(closed_, true))
        {
            if (auto* raw = std::get_if<http::tunnel>(&channel_))
            {
                raw->close();
                return;
            }
            auto& stream = std::get<extended>(channel_);
            *stream.aborted = !orderly_;
            stream.stop.request_cancellation();
            if (stream.finish)
            {
                stream.finish();
            }
        }
    }

    task<void> close_gracefully()
    {
        orderly_ = true;
        if (auto* raw = std::get_if<http::tunnel>(&channel_); raw && !closed_)
        {
            // The server closes the TCP connection after the closing handshake (RFC 6455 section 7.1.1). As
            // tcp::stream::close_gracefully does, it sends its FIN and discards input until the client's, for at most
            // close_linger, so that closing with unread input does not reset the connection under the client's last
            // reads. One deadline bounds both: a TLS close_notify can block, and a client may never send its FIN.
            try
            {
                co_await with_deadline(deadline::after(close_linger), linger(*raw));
            }
            catch (const std::exception&) // NOLINT(bugprone-empty-catch): the connection closes below in any case
            {
            }
        }
        close();
    }

    // The I/O of a switched HTTP/1.1 connection inherits the caller's cancellation and deadline, and close() closes
    // the connection under it. An extended CONNECT stream's I/O is also cancelled by close(), through its own source.
    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        if (auto* raw = std::get_if<http::tunnel>(&channel_))
        {
            return raw->read_some(bytes);
        }
        return read_stream(std::get<extended>(channel_), bytes);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        if (auto* raw = std::get_if<http::tunnel>(&channel_))
        {
            return raw->write_all(bytes);
        }
        auto& stream = std::get<extended>(channel_);
        return with_cancellation(
            stream.stop.token(),
            stream.write(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))
        );
    }

private:
    friend struct pace::relay_access;
    using relay_socket_opt_in = relay_access::socket_opt_in;

    // Only a plain HTTP/1 Upgrade exposes a socket. Check on every read:
    // bytes already received with the handshake have to be replayed first.
    tcp::stream* relay_socket(bool reading) noexcept
    {
        auto* raw = std::get_if<http::tunnel>(&channel_);
        return raw && !closed_ ? relay_access::forwarded_socket(*raw, reading) : nullptr;
    }

    static constexpr std::chrono::milliseconds close_linger{100};
    static constexpr std::size_t close_discard_limit = std::size_t{64} * 1024;

    static task<std::size_t> read_stream(extended& stream, std::span<std::byte> bytes)
    {
        if (stream.offset == stream.pending.size())
        {
            stream.pending = co_await with_cancellation(stream.stop.token(), stream.reader->read());
            stream.offset = 0;
        }
        const auto count = std::min(bytes.size(), stream.pending.size() - stream.offset);
        std::copy_n(as_bytes(std::string_view(stream.pending)).data() + stream.offset, count, bytes.data());
        stream.offset += count;
        co_return count;
    }

    static task<void> linger(http::tunnel& raw)
    {
        co_await raw.shutdown_write();
        std::array<std::byte, 4096> discarded{};
        std::size_t total = 0;
        while (total < close_discard_limit)
        {
            const auto count = co_await raw.read_some(discarded);
            if (count == 0)
            {
                break;
            }
            total += count;
        }
    }

    io_context* io_;
    std::variant<http::tunnel, extended> channel_;
    std::string protocol_;
    bool closed_ = false, orderly_ = false;
};

template <class Transport>
struct basic_stream<Transport>::implementation
{
    Transport transport;
    role mode;
    limits bounds;
    std::string pending, protocol, close_reason;
    std::size_t initial_input = 0, small_frames_to_shrink = 0;
    // Only the writer can trim this buffer. A message_stream can still be sending from it during a receive.
    std::unique_ptr<char[]> output;
    std::size_t output_capacity = 0;
    unsigned small_writes = 0;
    bool trim_buffers = false, bound_buffers = false;
    // Read-ahead, allocated by the first read: a frame that fits is parsed from one read, header and payload.
    // Unless bounded, a data frame that does not fit raises input_wanted and a run of small frames lowers it
    // again. Payloads beyond the buffer are read into the message directly.
    // Its size is its capacity. It is a std::vector so that it can become a received message (adopt_input), which
    // means that a reallocation, made only when input_wanted changes, zero-fills it.
    std::vector<std::byte> input;
    std::size_t input_wanted = 0, input_begin = 0, input_end = 0;
    unsigned small_frames = 0;
    // Whether the last direct TCP read filled its buffer, so that the socket may hold more: as for tcp::stream's
    // reads, a short read is followed by a readiness wait instead of a recv that would fail.
    bool input_ready = true;
    std::array<char, largest_frame_header> frame_header{};
    // Storage of a message that send() has written, which the next receive() of that type fills instead of
    // allocating: an echo loop then reuses one buffer. Kept only up to the read-ahead's wanted size, and released
    // when that size shrinks back to initial_input.
    std::string spare_text;
    std::vector<std::byte> spare_binary;
    std::optional<std::uint16_t> close_code;

    enum direction : unsigned
    {
        reading = 1,
        writing = 2,
        exclusive = 4
    };

    // A full read followed by an immediate write need not suspend on a
    // readiness backend. Bound such runs across public calls and in both
    // directions so a busy peer cannot starve accepts, timers or other streams.
    static constexpr std::size_t turn_bytes = std::size_t{32} * 1024;
    std::size_t remaining = turn_bytes;

    void account_traffic(std::size_t bytes) noexcept
    {
        // Charge a minimum even for empty frames.
        remaining -= std::min(remaining, std::max<std::size_t>(bytes, 16));
    }

    unsigned busy = 0;
    bool upgraded = false, close_sent = false, close_received = false;
    bool replying = false, writer_paused = false;
    pace::detail::reactor_signal writable;

    implementation(Transport socket, role value, limits maximum)
        : transport(std::move(socket))
        , mode(value)
        , bounds(maximum)
        , writable(transport.context())
    {
        if ((mode != role::client && mode != role::server) || bounds.max_header_bytes < 64
            || bounds.max_header_bytes > std::size_t{1024} * 1024 || bounds.max_frame_bytes == 0
            || bounds.max_message_bytes == 0 || bounds.max_fragments == 0 || bounds.max_control_frames == 0
            || bounds.max_frame_bytes > bounds.max_message_bytes)
        {
            throw std::invalid_argument("invalid WebSocket role/limits");
        }
        const auto policy = pace::detail::limits_for(transport.context().profile());
        input_wanted = initial_input = policy.websocket_initial_bytes;
        small_frames_to_shrink = policy.websocket_shrink_frames;
        trim_buffers = policy.trim_websocket_buffers;
        bound_buffers = policy.bound_websocket_buffers;
        if constexpr (std::is_same_v<Transport, tunnel_transport>)
        {
            upgraded = true;
            protocol = transport.take_protocol();
        }
    }

    // The state check of every operation: one inline test, with the failures thrown by check_state().
    PACE_ALWAYS_INLINE void check() const
    {
        const auto& io = transport.context();
        if (io.stopped() || !transport.is_open() || active_context != &io || !upgraded) [[unlikely]]
        {
            check_state(true);
        }
    }

    void check_state(bool require_upgrade) const
    {
        if (transport.context().stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (!transport.is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::bad_file_descriptor));
        }
        if (io_context::current() != &transport.context())
        {
            throw std::logic_error("WebSocket operation must run on its owning context");
        }
        if (require_upgrade && !upgraded)
        {
            throw std::logic_error("WebSocket upgrade is incomplete");
        }
#ifdef PACE_HAS_TLS
        if constexpr (std::is_same_v<Transport, tls::stream>)
        {
            if (!require_upgrade)
            {
                const auto selected = transport.selected_protocol();
                if (!selected.empty() && selected != "http/1.1")
                {
                    throw std::logic_error("WebSocket HTTP/1 upgrade requires http/1.1 ALPN");
                }
            }
        }
#endif
    }

    struct operation
    {
        implementation& state;
        direction side;

        explicit operation(implementation& value, direction requested = exclusive)
            : state(value)
            , side(requested)
        {
            if (state.busy != 0)
            {
                if (side == exclusive || (state.busy & (exclusive | side)))
                {
                    throw std::logic_error("another WebSocket operation is pending in this direction");
                }
                if constexpr (requires { state.transport.supports_concurrent_io(); })
                {
                    if (!state.transport.supports_concurrent_io())
                    {
                        throw std::logic_error("WebSocket transport requires exclusive access");
                    }
                }
            }
            state.busy |= side;
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            state.busy &= ~static_cast<unsigned>(side);
            if (side == writing && state.replying)
            {
                state.writable.notify();
            }
        }
    };

    // Only a reader answering a control frame can contend with the application
    // writer. The writer lends the encoder at a frame (or bounded batch) boundary.
    // No queue, extra task or notification is needed for uncontended data.
    task<void> yield_to_reply()
    {
        net::pending_operation paused(writer_paused, "WebSocket writer already paused");
        writable.notify();
        while (replying)
        {
            check();
            co_await writable.wait();
        }
        if (!close_received)
        {
            check();
        }
    }

    task<void> reply(unsigned opcode, std::string_view data)
    {
        // Release the writer even when a cancelled or failed control write unwinds.
        struct resume_writer
        {
            implementation& state;

            explicit resume_writer(implementation& value) noexcept
                : state(value)
            {
            }

            resume_writer(const resume_writer&) = delete;
            resume_writer& operator=(const resume_writer&) = delete;

            ~resume_writer()
            {
                if (state.writer_paused)
                {
                    state.writable.notify();
                }
            }
        } resume{*this};

        net::pending_operation pending_reply(replying, "another WebSocket reply is pending");
        while ((busy & writing) && !writer_paused)
        {
            check();
            co_await writable.wait();
        }
        check();
        if (opcode != 8 || !close_sent)
        {
            co_await frame(opcode, data);
            close_sent |= opcode == 8;
            finish_write();
        }
    }

    std::size_t buffered() const noexcept
    {
        return input_end - input_begin;
    }

    // The free tail of the read-ahead buffer, with the buffered bytes moved to its front. Callers read only
    // while a frame header is incomplete or the buffer is empty, so at most a partial header moves.
    std::span<std::byte> read_space()
    {
        const auto count = buffered();
        if (input.size() < input_wanted || (input.size() > input_wanted && count <= largest_frame_header))
        {
            std::vector<std::byte> resized(input_wanted);
            if (count != 0)
            {
                std::copy_n(input.data() + input_begin, count, resized.data());
            }
            input = std::move(resized);
        }
        else if (count != 0 && input_begin != 0)
        {
            std::memmove(input.data(), input.data() + input_begin, count);
        }
        input_begin = 0;
        input_end = count;
        return std::span(input).subspan(count);
    }

    char* input_data() noexcept
    {
        return reinterpret_cast<char*>(input.data());
    }

    void received(std::size_t count) noexcept
    {
        if (count == no_input)
        {
            return;
        }
        input_end += count;
    }

    // Keeps the storage of a message that is no longer needed for the next received message of its type.
    void recycle(message& value) noexcept
    {
        const auto limit = std::min(input_wanted, largest_input);
        if (auto* text = std::get_if<std::string>(&value.payload); text && text->capacity() <= limit)
        {
            text->clear();
            spare_text = std::move(*text);
        }
        else if (auto* bytes = std::get_if<std::vector<std::byte>>(&value.payload); bytes && bytes->capacity() <= limit)
        {
            // Not cleared: when it becomes the read-ahead (see adopt_input), resizing it fills only past its size.
            spare_binary = std::move(*bytes);
        }
    }

    // Frame bytes that arrived with the HTTP head become the first read-ahead bytes.
    void buffer_pending()
    {
        if (!pending.empty())
        {
            input_wanted = std::max(input_wanted, pending.size());
            const auto space = read_space();
            std::copy_n(pending.data(), pending.size(), reinterpret_cast<char*>(space.data()));
            input_end += pending.size();
        }
        std::string().swap(pending);
    }

    task<head> read_head()
    {
        for (;;)
        {
            const auto end = pending.find("\r\n\r\n");
            if (end != std::string::npos)
            {
                if (end + 4 > bounds.max_header_bytes)
                {
                    invalid("WebSocket upgrade head limit exceeded");
                }
                auto result = parse_head(std::string_view(pending).substr(0, end + 4));
                pending.erase(0, end + 4);
                co_return result;
            }
            if (pending.size() >= bounds.max_header_bytes)
            {
                invalid("WebSocket upgrade head limit exceeded");
            }
            std::array<char, 2048> bytes{};
            const auto count = co_await transport.read_some(as_writable_bytes(
                std::span<char>(bytes).first(std::min(bytes.size(), bounds.max_header_bytes - pending.size()))
            ));
            if (!count)
            {
                invalid("EOF during WebSocket upgrade");
            }
            pending.append(bytes.data(), count);
        }
    }

    // Writes one frame. Over TCP the frame is sent from this coroutine frame when the socket takes all of it.
    auto frame(unsigned opcode, std::string_view data, bool final = true)
    {
#ifndef _WIN32
        if constexpr (std::is_same_v<Transport, tcp::stream> || std::is_same_v<Transport, tunnel_transport>)
        {
            auto* plain = relay_access::forwarded_socket(transport, false);
            const auto bytes = encode_frame(opcode, data, final, plain != nullptr);
            return direct_write{transport, plain, bytes.head, bytes.tail};
        }
        else
#endif
        {
            return write_frame(transport, opcode, data, final);
        }
    }

#if defined(__linux__)
    template <class Operation>
    decltype(auto) native_post(Operation& work)
    {
        if constexpr (std::is_same_v<Transport, tunnel_transport>)
        {
            return tunnel_transport::session_watch::posted<Operation>(transport.session, work);
        }
        else
        {
            return work;
        }
    }
#endif

    auto write_batch(std::span<const std::byte> bytes)
    {
#ifndef _WIN32
        if constexpr (std::is_same_v<Transport, tcp::stream> || std::is_same_v<Transport, tunnel_transport>)
        {
            return direct_write{transport, relay_access::forwarded_socket(transport, false), bytes};
        }
        else
#endif
        {
            return transport.write_all(bytes);
        }
    }

    task<void> finish_close()
    {
        return transport.close_gracefully();
    }

    // The bytes of one encoded frame: `head`, then `tail` (empty unless the payload is sent from the caller's
    // storage).
    struct encoded
    {
        std::span<const std::byte> head;
        std::span<const std::byte> tail;
    };

    void reset_output() noexcept
    {
        output.reset();
        output_capacity = 0;
        small_writes = 0;
    }

    // A fragmented send can reuse the same allocation across frames. Release it after the last write has
    // returned, before an idle connection can retain a full copy of the message.
    void finish_write() noexcept
    {
        if (bound_buffers && output_capacity > initial_input)
        {
            reset_output();
        }
    }

    void reserve_output(std::size_t size)
    {
        if (output_capacity < size)
        {
            output = std::make_unique_for_overwrite<char[]>(size);
            output_capacity = size;
        }
    }

    void account_write(std::size_t bytes)
    {
        if (trim_buffers && !bound_buffers && output_capacity > initial_input)
        {
            if (bytes > initial_input - largest_frame_header)
            {
                small_writes = 0;
            }
            else if (++small_writes >= small_frames_to_shrink)
            {
                reset_output();
            }
        }
    }

    // A single frame can gather its unmasked payload from the caller. A batch reserves room up front for
    // each payload and a full header, and encodes directly at the next free position in output.
    encoded encode_frame(
        unsigned opcode,
        std::string_view data,
        bool final,
        [[maybe_unused]] bool gather,
        char* destination = nullptr
    )
    {
        if (!destination && opcode < 8)
        {
            account_write(data.size());
        }
        auto& header = frame_header;
        std::size_t header_size = 2;
        const auto mask = mode == role::client ? 0x80 : 0;
        header[0] = static_cast<char>((final ? 0x80 : 0) | opcode);
        if (data.size() < 126)
        {
            header[1] = static_cast<char>(mask | data.size());
        }
        else if (data.size() <= 65535)
        {
            header[1] = static_cast<char>(mask | 126);
            header[2] = static_cast<char>(data.size() >> 8);
            header[3] = static_cast<char>(data.size());
            header_size = 4;
        }
        else
        {
            header[1] = static_cast<char>(mask | 127);
            for (int shift = 56; shift >= 0; shift -= 8)
            {
                header[header_size++] = static_cast<char>(static_cast<std::uint64_t>(data.size()) >> shift);
            }
        }
#ifndef _WIN32
        if (gather && !mask && data.size() >= gather_payload)
        {
            return {as_bytes(std::string_view(header.data(), header_size)), as_bytes(data)};
        }
#endif
        std::array<unsigned char, 4> key{};
        if (mask)
        {
            pace::random_bytes(key);
            std::copy_n(key.data(), key.size(), header.data() + header_size);
            header_size += key.size();
        }
        // Single writes own frame_header until the write finishes. Use its
        // unused tail for small payloads, including Close replies. A batch
        // always supplies a separate destination for each frame.
        const auto size = header_size + data.size();
        if (!destination && size <= header.size())
        {
            destination = header.data();
        }
        else
        {
            if (!destination)
            {
                reserve_output(size);
                destination = output.get();
            }
            // A longer header uses a fixed-size copy whose unused tail is
            // overwritten by the payload.
            if (header_size == 2)
            {
                std::memcpy(destination, header.data(), 2);
            }
            else
            {
                std::memcpy(destination, header.data(), header.size());
            }
        }
        if (mask)
        {
            mask_move(destination + header_size, data.data(), data.size(), reinterpret_cast<const char*>(key.data()));
        }
        else if (!data.empty())
        {
            std::memcpy(destination + header_size, data.data(), data.size());
        }
        return {as_bytes(std::span<const char>(destination, size)), {}};
    }

    // Encodes one frame and returns the transport's write. Not a coroutine: the frame's bytes live in this
    // object or, for a gathered payload, with the caller until the write ends.
    template <class Output>
    task<void> write_frame(Output& sink, unsigned opcode, std::string_view data, bool final)
    {
#ifndef _WIN32
        if constexpr (std::is_same_v<Output, tcp::stream>)
        {
            const auto bytes = encode_frame(opcode, data, final, true);
            if (!bytes.tail.empty())
            {
                return tcp::gather_write::send(sink, bytes.head, bytes.tail);
            }
            return sink.write_all(bytes.head);
        }
#endif
        return sink.write_all(encode_frame(opcode, data, final, false).head);
    }

    // The fixed header and payload have already been accounted for.
    std::size_t encode_short(char* bytes, unsigned opcode, std::string_view data)
    {
        if (data.size() >= 126)
        {
            return encode_frame(opcode, data, true, false, bytes).head.size();
        }
        bytes[0] = static_cast<char>(0x80 | opcode);
        bytes[1] = static_cast<char>(data.size());
        if (!data.empty())
        {
            std::memcpy(bytes + 2, data.data(), data.size());
        }
        return 2 + data.size();
    }

    // Use the writer's idle storage to validate and encode a whole bounded
    // server batch without rescanning the slots. No write or suspension is
    // allowed until the last message has also passed validation. If the
    // batch doesn't fit, keep the validated prefix's charge and leave its
    // bytes unpublished. The regular writer will encode all messages.
    std::span<const std::byte> stage_short(
        std::span<const message>& messages,
        std::size_t chunk,
        const cancellation_token& cancellation,
        std::size_t& validation
    )
    {
        if (messages.empty() || messages.size() > turn_bytes / gather_payload
            || messages.size() * largest_frame_header > initial_input)
        {
            return {};
        }
        // The count and size bounds imply at most one validation turn.
        // Keep the normal batch allowance of a full header per message.
        const bool in_header = messages.size() == 1 && output_capacity < frame_header.size();
        auto* target = in_header ? frame_header.data() : output.get();
        const auto capacity = in_header ? frame_header.size() : output_capacity;
        auto room = initial_input - messages.size() * largest_frame_header;
        std::size_t used = 0;
        std::size_t charge = 0;
        for (std::size_t i = 0; i < messages.size(); ++i)
        {
            cancellation.throw_if_cancelled();
            const auto& value = messages[i];
            const auto data = payload_view(value);
            const auto header = data.size() < 126 ? 2U : 4U;
            if (data.size() >= gather_payload || data.size() > chunk || data.size() > room
                || data.size() + header > capacity - used)
            {
                messages = messages.subspan(i);
                validation -= charge;
                return {};
            }
            // Every staged frame is final. chunk is at most max_frame_bytes,
            // which is at most max_message_bytes, so only text needs validation.
            const auto opcode = value.type() == message_type::text ? 1U : 2U;
            if (opcode == 1 && !pace::detail::valid_utf8(data))
            {
                throw std::invalid_argument("invalid or oversized outgoing WebSocket message");
            }
            charge += opcode == 1 ? std::max<std::size_t>(16, data.size()) : 16;
            used += encode_short(target + used, opcode, data);
            room -= data.size();
        }
        messages = {};
        return as_bytes(std::span<const char>(target, used));
    }

    // Reserve at most the profile's initial window. Account for the full header copy of each
    // frame, even for zero-length messages. A lone or fragmented message uses frame() as usual.
    std::span<const std::byte> encode_batch(std::span<const message>& messages, std::size_t chunk)
    {
        std::size_t space = initial_input;
        std::size_t count = 0;
        for (const auto& value : messages)
        {
            const auto size = payload_view(value).size();
            if (size > chunk || space < largest_frame_header || size > space - largest_frame_header)
            {
                break;
            }
            space -= largest_frame_header + size;
            ++count;
        }
        if (count < 2)
        {
            return {};
        }
        const auto bound = initial_input - space;
        account_write(bound - largest_frame_header);
        reserve_output(bound);
        std::size_t used = 0;
        for (const auto& value : messages.first(count))
        {
            const auto opcode = value.type() == message_type::text ? 1U : 2U;
            const auto data = payload_view(value);
            auto* const bytes = output.get() + used;
            // This batch already owns the storage for each complete frame.
            if (mode == role::server && data.size() < 126)
            {
                used += encode_short(bytes, opcode, data);
            }
            else
            {
                used += encode_frame(opcode, data, true, false, bytes).head.size();
            }
        }
        messages = messages.subspan(count);
        return as_bytes(std::span<const char>(output.get(), used));
    }

    std::size_t validate_message(const message& value, std::size_t chunk) const
    {
        const auto data = payload_view(value);
        if (data.size() > bounds.max_message_bytes
            || (value.type() == message_type::text && !pace::detail::valid_utf8(data)))
        {
            throw std::invalid_argument("invalid or oversized outgoing WebSocket message");
        }
        if (data.size() > chunk && (data.size() - 1) / chunk + 1 > bounds.max_fragments)
        {
            throw std::invalid_argument("outgoing WebSocket fragment limit exceeded");
        }
        // Only text scans the entire payload. Charge binary messages by count.
        return value.type() == message_type::text ? data.size() : 0;
    }

    // Single sends own and recycle the message. A batch borrows the caller's slots until the last write.
    template <class Values>
    task<void> send(Values values, std::size_t fragment_bytes)
    {
        operation active(*this, writing);
        std::span<const message> messages;
        if (close_received)
        {
            throw std::logic_error("cannot send WebSocket data after close");
        }
        try
        {
            check();
            if (close_sent)
            {
                throw std::logic_error("cannot send WebSocket data after close");
            }
            constexpr bool single = std::is_same_v<Values, message>;
            if constexpr (single)
            {
                messages = std::span(&values, 1);
            }
            else
            {
                messages = values;
            }
            const auto chunk =
                fragment_bytes ? std::min(fragment_bytes, bounds.max_frame_bytes) : bounds.max_frame_bytes;
            const auto& cancellation = co_await current_token{};
            [[maybe_unused]] std::span<const std::byte> staged;
            if constexpr (single)
            {
                cancellation.throw_if_cancelled();
                validate_message(values, chunk);
            }
            else
            {
                // A caller can supply an arbitrarily long span. Bound validation work
                // separately so an invalid suffix still prevents every data write.
                std::size_t validation = turn_bytes;
                auto unchecked = messages;
                // The control writer can borrow the encoder when we yield.
                // Only stage when we can issue the write without yielding.
                if (mode == role::server && output_capacity <= initial_input && remaining && !replying)
                {
                    staged = stage_short(unchecked, chunk, cancellation, validation);
                }
                for (const auto& value : unchecked)
                {
                    if (!validation)
                    {
                        validation = remaining = turn_bytes;
                        co_await transport.context().yield();
                        check();
                        if (replying)
                        {
                            co_await yield_to_reply();
                        }
                        if (close_received)
                        {
                            break;
                        }
                    }
                    cancellation.throw_if_cancelled();
                    const auto scanned = validate_message(value, chunk);
                    validation -= std::min(validation, std::max<std::size_t>(scanned, 16));
                }
            }
            while (!messages.empty())
            {
                if (!remaining)
                {
                    remaining = turn_bytes;
                    co_await transport.context().yield();
                    check();
                }
                if (replying)
                {
                    co_await yield_to_reply();
                }
                if (close_received)
                {
                    break;
                }
                if constexpr (!single)
                {
                    cancellation.throw_if_cancelled();
                    auto bytes = staged;
                    auto charge = bytes.size();
                    if (!bytes.empty())
                    {
                        if (messages.size() == 1)
                        {
                            charge = payload_view(messages.front()).size();
                        }
                        messages = {};
                    }
                    else if (messages.size() > 1)
                    {
                        bytes = encode_batch(messages, chunk);
                        charge = bytes.size();
                    }
#if defined(__linux__)
                    if constexpr (relay_access::spliceable<Transport>)
                    {
                        // A batch can contain just one message. Keep the bytes in the
                        // same output buffer and retain gathering for large frames.
                        auto* socket = relay_access::forwarded_socket(transport, false);
                        if (socket && socket_completion_access::enabled(socket->context(), false))
                        {
                            if (bytes.empty())
                            {
                                const auto& next = messages.front();
                                const auto data = payload_view(next);
                                if (data.size() <= chunk && data.size() < gather_payload)
                                {
                                    const auto opcode = next.type() == message_type::text ? 1U : 2U;
                                    bytes = encode_frame(opcode, data, true, false).head;
                                    charge = data.size();
                                    messages = messages.subspan(1);
                                }
                            }
                            if (!bytes.empty())
                            {
                                // Release the write guard before retrying a short completion.
                                {
                                    tcp::gather_write::single_send sending(*socket);
                                    auto work = sending.post(bytes);
                                    const auto sent = co_await native_post(work);
                                    bytes = bytes.subspan(sending.sent(sent));
                                }
                                if (!bytes.empty())
                                {
                                    co_await socket->write_all(bytes);
                                }
                                account_traffic(charge);
                                continue;
                            }
                        }
                    }
#endif
                    if (!bytes.empty())
                    {
                        co_await write_batch(bytes);
                        account_traffic(charge);
                        continue;
                    }
                }
                const auto& value = messages.front();
                const auto data = payload_view(value);
                auto opcode = value.type() == message_type::text ? 1U : 2U;
                std::size_t offset = 0;
                do
                {
                    const auto count = std::min(chunk, data.size() - offset);
                    cancellation.throw_if_cancelled();
                    co_await frame(opcode, data.substr(offset, count), offset + count == data.size());
                    opcode = 0;
                    offset += count;
                    account_traffic(count);
                    if (offset < data.size() && !remaining)
                    {
                        remaining = turn_bytes;
                        co_await transport.context().yield();
                        check();
                    }
                    if (offset < data.size() && replying)
                    {
                        co_await yield_to_reply();
                    }
                    if (offset < data.size() && close_received)
                    {
                        break;
                    }
                } while (offset < data.size());
                if (offset < data.size())
                {
                    break;
                }
                messages = messages.subspan(1);
            }
            finish_write();
            if constexpr (single)
            {
                recycle(values);
            }
        }
        catch (...)
        {
            transport.close();
            throw;
        }
        if (!messages.empty())
        {
            throw std::system_error(std::make_error_code(std::errc::broken_pipe));
        }
    }

    // The parse state of one message across its frames.
    struct assembly
    {
        bool fragmented = false;
        std::size_t fragments = 0;
        std::size_t controls = 0;
        std::size_t total = 0;
    };

    // One parsed frame header.
    struct frame_info
    {
        unsigned opcode = 0;
        bool final = false;
        bool masked = false;
        bool control = false;
        std::size_t size = 0;
        std::array<char, 4> key{};
    };

    // Parses and checks the frame header at the front of the read-ahead, without suspending. When the bytes the
    // checks have reached are not all buffered, returns false with `need` set to their count; the caller reads and
    // calls again, and the checks so far run again on the same bytes. A violation is thrown as soon as the bytes
    // that show it are buffered. On success consumes the header and returns true.
    // After the first message of a batch, leave anything requiring a read, reassembly or a control response
    // untouched for the next receive. This mode never consumes just a header.
    bool parse_frame(const assembly& state, frame_info& frame, std::size_t& need, bool complete_data_only = false)
    {
        if (buffered() < 2)
        {
            need = 2;
            return false;
        }
        const auto* bytes = input_data() + input_begin;
        const auto first = static_cast<unsigned char>(bytes[0]);
        const auto second = static_cast<unsigned char>(bytes[1]);
        const unsigned opcode = first & 15;
        const bool final = (first & 0x80) != 0;
        const bool masked = (second & 0x80) != 0;
        const bool control = (opcode & 8) != 0;
        if (complete_data_only && (!final || control))
        {
            return false;
        }
        if (control && state.controls >= bounds.max_control_frames)
        {
            invalid("WebSocket control frame limit exceeded", 1008);
        }
        if ((first & 0x70) || (opcode != 0 && opcode != 1 && opcode != 2 && opcode != 8 && opcode != 9 && opcode != 10))
        {
            invalid("WebSocket reserved bits/opcode without negotiated extension");
        }
        if (masked != (mode == role::server))
        {
            invalid("incorrect WebSocket masking direction");
        }
        std::uint64_t length = second & 127;
        if (control && (!final || length > 125))
        {
            invalid("invalid fragmented/oversized WebSocket control frame");
        }
        std::size_t header = 2;
        if (length == 126 || length == 127)
        {
            const auto extended = length == 126 ? 2U : 8U;
            header += extended;
            if (buffered() < header)
            {
                need = header;
                return false;
            }
            if (extended == 8 && (static_cast<unsigned char>(bytes[2]) & 0x80))
            {
                invalid("invalid WebSocket 64-bit length");
            }
            length = 0;
            for (unsigned i = 0; i < extended; ++i)
            {
                length = (length << 8) | static_cast<unsigned char>(bytes[2 + i]);
            }
            if ((extended == 2 && length < 126) || (extended == 8 && length <= 65535))
            {
                invalid("nonminimal WebSocket length encoding");
            }
        }
        if (!control)
        {
            if (length > bounds.max_frame_bytes || length > bounds.max_message_bytes - state.total)
            {
                invalid("WebSocket frame/message limit exceeded", 1009);
            }
            if (state.fragments >= bounds.max_fragments)
            {
                invalid("WebSocket fragment limit exceeded", 1009);
            }
            if (opcode == 0 && !state.fragmented)
            {
                invalid("unexpected WebSocket continuation");
            }
            if (opcode != 0 && state.fragmented)
            {
                invalid("new message inside fragmented WebSocket message");
            }
        }
        if (masked)
        {
            if (buffered() < header + frame.key.size())
            {
                need = header + frame.key.size();
                return false;
            }
            std::memcpy(frame.key.data(), bytes + header, frame.key.size());
            header += frame.key.size();
        }
        if (complete_data_only && length > buffered() - header)
        {
            return false;
        }
        frame.opcode = opcode;
        frame.final = final;
        frame.masked = masked;
        frame.control = control;
        frame.size = static_cast<std::size_t>(length);
        input_begin += header;
        return true;
    }

    // An unfragmented, completely buffered frame can be unmasked as it
    // moves into a retained slot. No payload bytes need a second pass.
    template <class Container>
    char* unmask_slot(Container& data, frame_info& frame, std::size_t& ready)
    {
        data.resize(frame.size);
        auto* target = reinterpret_cast<char*>(data.data());
        mask_move(target, input_data() + input_begin, frame.size, frame.key.data());
        input_begin += frame.size;
        ready = frame.size;
        frame.masked = false;
        return target;
    }

    // Starts the payload of the parsed `frame`: counts the frame, applies the read-ahead's shrink policy, and
    // appends the payload bytes already buffered to `result` (data) or `control_data`, or adopts the read-ahead as
    // the message's storage (unmasking it, which clears frame.masked). Returns where the payload starts and sets
    // `ready` to the number of its bytes already filled.
    char* start_payload(
        assembly& state,
        frame_info& frame,
        message& result,
        bool reuse_slot,
        std::string& control_data,
        std::size_t& ready
    )
    {
        const auto size = frame.size;
        if (frame.control)
        {
            ++state.controls;
        }
        else
        {
            ++state.fragments;
            // Small frames no longer need a grown buffer; anything larger keeps it.
            if (size > initial_input - largest_frame_header)
            {
                small_frames = 0;
            }
            else if (input_wanted > initial_input && ++small_frames >= small_frames_to_shrink)
            {
                input_wanted = initial_input;
                small_frames = 0;
                // Spares follow the read-ahead back to its initial size.
                if (spare_text.capacity() > initial_input)
                {
                    std::string().swap(spare_text);
                }
                if (spare_binary.capacity() > initial_input)
                {
                    std::vector<std::byte>().swap(spare_binary);
                }
            }
            // The message keeps the buffer's capacity, so only a payload that fills at least half of it is adopted,
            // and only when a spare can replace the buffer without allocating.
            const bool adoptable =
                frame.opcode == 2 && frame.final && size >= adopt_payload && size >= input.size() / 2;
            if (adoptable && buffered() >= size)
            {
                if (reuse_slot)
                {
                    recycle(result);
                }
                if (spare_binary.capacity() >= input.size())
                {
                    ready = size;
                    return adopt_input(frame, result);
                }
                reuse_slot = false;
            }
            // A caller-provided batch slot can receive the next frame in place.
            // Keep the same retention limit as the single-message spare.
            const auto limit = std::min(input_wanted, largest_input);
            if (frame.opcode == 1)
            {
                auto* text = std::get_if<std::string>(&result.payload);
                if (reuse_slot && text && text->capacity() <= limit)
                {
                    if (frame.masked && size <= buffered())
                    {
                        return unmask_slot(*text, frame, ready);
                    }
                    text->clear();
                }
                else
                {
                    result.payload.template emplace<std::string>(std::exchange(spare_text, {}));
                }
            }
            else if (frame.opcode == 2)
            {
                auto* data = std::get_if<std::vector<std::byte>>(&result.payload);
                if (!reuse_slot || !data || data->capacity() > limit)
                {
                    data = &result.payload.template emplace<std::vector<std::byte>>(std::exchange(spare_binary, {}));
                }
                else if (frame.masked && size <= buffered())
                {
                    return unmask_slot(*data, frame, ready);
                }
                data->clear();
                // A message that could have been adopted gets the read-ahead's capacity, so that once sent it can
                // replace the read-ahead.
                if (adoptable)
                {
                    data->reserve(input.size());
                }
            }
        }
        ready = std::min(size, buffered());
        const auto* bytes = input_data() + input_begin;
        input_begin += ready;
        if (frame.control)
        {
            return append_payload(control_data, bytes, ready, size);
        }
        if (auto* text = std::get_if<std::string>(&result.payload))
        {
            return append_payload(*text, bytes, ready, size);
        }
        return append_payload(*std::get_if<std::vector<std::byte>>(&result.payload), bytes, ready, size);
    }

    // Makes the read-ahead, which holds the whole payload of the unfragmented binary `frame`, the storage of
    // `result`: the payload moves to the buffer's front (unmasked on the way), and the spare message buffer, at
    // least as large, becomes the read-ahead with the bytes that followed the frame. Saves copying the payload out
    // of the read-ahead; for an echo the two buffers alternate without allocating.
    char* adopt_input(frame_info& frame, message& result)
    {
        const auto size = frame.size;
        // The spare has the capacity, so this fills only past its old size (the previous message's payload) and
        // does not allocate.
        auto next = std::exchange(spare_binary, {});
        next.resize(input.size());
        auto* const data = input_data();
        if (frame.masked)
        {
            mask_move(data, data + input_begin, size, frame.key.data());
            frame.masked = false;
        }
        else
        {
            std::memmove(data, data + input_begin, size);
        }
        // The payload moved toward the front, so the bytes after it are intact.
        const auto rest = input_end - input_begin - size;
        if (rest != 0)
        {
            std::memcpy(next.data(), data + input_begin + size, rest);
        }
        input.resize(size);
        auto& payload = result.payload.template emplace<std::vector<std::byte>>(std::exchange(input, std::move(next)));
        input_begin = 0;
        input_end = rest;
        return reinterpret_cast<char*>(payload.data());
    }

    // An awaitable read of the transport into `bytes`: tcp::stream's own read without its coroutine frame when the
    // basic_stream reads itself, otherwise the transport's read_some.
    template <class Wire>
    auto read_input(Wire& wire, std::span<std::byte> bytes)
    {
#ifndef _WIN32
        if constexpr (
            std::is_same_v<Wire, implementation>
            && (std::is_same_v<Transport, tcp::stream> || std::is_same_v<Transport, tunnel_transport>)
        )
        {
            return direct_read{transport, input_ready, bytes};
        }
        else
#endif
        {
            return wire.transport.read_some(bytes);
        }
    }

    static constexpr std::size_t short_header = 6; // Two bytes plus the masking key.

    // Drain complete, masked short messages, including the first one, directly
    // into reusable slots. Leave all other headers to the full parser, including
    // any frame that might need a read, a control reply or reassembly.
    std::size_t receive_short(std::span<message> slots)
    {
        // Each frame is a whole message. The constructor guarantees a positive
        // fragment limit and max_frame_bytes <= max_message_bytes.
        const auto limit = std::min<std::size_t>(adopt_payload - 1, bounds.max_frame_bytes);
        std::size_t count = 0;
        while (count < slots.size() && remaining && buffered() >= short_header)
        {
            check();
            const auto* bytes = input_data() + input_begin;
            const auto tag = static_cast<unsigned char>(bytes[0]);
            const auto length = static_cast<unsigned char>(bytes[1]);
            if ((tag != 0x81 && tag != 0x82) || !(length & 0x80))
            {
                break;
            }
            auto size = static_cast<std::size_t>(length & 0x7f);
            auto header = short_header;
            // Leave invalid or incomplete extended lengths untouched. A
            // 64-bit payload cannot fit in the initial read-ahead.
            if (size >= 126) [[unlikely]]
            {
                if (size != 126 || buffered() < header + 2)
                {
                    break;
                }
                header += 2;
                size = static_cast<unsigned char>(bytes[2]) * 256U + static_cast<unsigned char>(bytes[3]);
                if (size < 126)
                {
                    break;
                }
            }
            if (size > limit || size > buffered() - header)
            {
                break;
            }
            const auto decode = [&](auto* data)
            {
                if (!data || data->capacity() > initial_input)
                {
                    return false;
                }
                if (data->size() != size)
                {
                    data->resize(size);
                }
                mask_move(reinterpret_cast<char*>(data->data()), bytes + header, size, bytes + header - 4);
                return true;
            };
            auto& slot = slots[count].payload;
            auto* text = std::get_if<std::string>(&slot);
            const bool ready = tag == 0x81 ? decode(text) : decode(std::get_if<std::vector<std::byte>>(&slot));
            if (!ready)
            {
                break;
            }
            input_begin += header + size;
            account_traffic(size);
            if (text && !pace::detail::valid_utf8(*text))
            {
                invalid("invalid WebSocket text UTF-8", 1007);
            }
            ++count;
        }
        return count;
    }

    // The whole receive path in one coroutine frame; header checks and payload bookkeeping run in plain functions.
    // `claim_reader` takes the read direction. With `report`, a protocol violation is answered with
    // its close frame (best effort) and every failure closes the transport; without it, failures propagate
    // untouched.
    template <bool batch>
    using receive_result = std::conditional_t<batch, std::size_t, std::optional<message>>;

    template <bool batch = false, bool with_result = false, class Wire>
    task<result_access::value<with_result, receive_result<batch>>> receive(
        Wire& wire,
        bool claim_reader = false,
        bool report = true,
        std::span<message> destination = {}
    )
    {
        std::optional<operation> active;
        if (claim_reader)
        {
            active.emplace(*this, reading);
        }
        if constexpr (batch)
        {
            if (destination.empty())
            {
                throw std::invalid_argument("empty WebSocket receive batch");
            }
        }
        if (close_received)
        {
            co_return receive_result<batch>{};
        }
        std::exception_ptr failure;
        // A zero-length read is an abnormal EOF even between messages.
        // Exit the parser with a status, sharing the usual close reporting.
        std::uint16_t code = 0;
        const auto& cancellation = co_await current_token{};
        try
        {
            message assembled;
            assembly state;
            std::size_t filled = 0;
            for (;;)
            {
                if (!remaining)
                {
                    remaining = turn_bytes;
                    co_await transport.context().yield();
                }
                check();
                frame_info frame;
                for (std::size_t need = 2;;)
                {
                    if constexpr (batch)
                    {
                        if (!state.fragmented && buffered() >= short_header && input_wanted == initial_input
                            && input.size() == initial_input && mode == role::server)
                        {
                            filled += receive_short(destination.subspan(filled));
                            if (filled && (filled == destination.size() || !buffered() || !remaining))
                            {
                                co_return filled;
                            }
                        }
                    }
                    if (buffered() >= need && parse_frame(state, frame, need, batch && filled != 0))
                    {
                        break;
                    }
                    if constexpr (batch)
                    {
                        if (filled != 0)
                        {
                            co_return filled;
                        }
                    }
                    cancellation.throw_if_cancelled();
                    std::size_t count = no_input;
#if defined(__linux__)
                    if constexpr (std::is_same_v<Wire, implementation> && relay_access::spliceable<Transport>)
                    {
                        // A tunnel exposes TCP only after its Upgrade read-ahead is drained.
                        auto* socket = relay_access::forwarded_socket(transport, true);
                        if (socket && tcp::read_hint::completion(*socket))
                        {
                            const auto space = read_space();
                            socket_io_result result;
                            // A fallback read must reacquire the TCP read guard.
                            {
                                auto work = tcp::read_hint::post(*socket, space);
                                result = co_await native_post(work);
                            }
                            if (!result.supported)
                            {
                                count = co_await tcp::read_hint::retry(*socket, space);
                            }
                            else
                            {
                                if (result.error)
                                {
                                    if constexpr (with_result)
                                    {
                                        // The throwing path closes in the exception handler below.
                                        transport.close();
                                    }
                                    co_return result_access::fail<with_result, receive_result<batch>>(
                                        result.error.code(),
                                        "TCP read_some"
                                    );
                                }
                                count = static_cast<std::size_t>(result.value);
                            }
                        }
                    }
#endif
                    if (count == no_input)
                    {
                        count = co_await read_input(wire, read_space());
                    }
                    if (!count)
                    {
                        code = 1002;
                        break;
                    }
                    received(count);
                }
                if (code)
                {
                    break;
                }
                const auto size = frame.size;
                // A peer may close in the middle of a fragmented message. Only
                // touch a slot when its complete message will be returned.
                const bool direct_slot = batch && frame.final && !frame.control && !state.fragmented;
                auto& result = direct_slot ? destination[filled] : assembled;
                std::string control_data;
                std::size_t ready = 0;
                auto* const payload = start_payload(state, frame, result, direct_slot, control_data, ready);
                if (ready < size)
                {
                    // Size the read-ahead for a whole frame like this one, when the bound allows it.
                    const auto wanted = (size + largest_frame_header + input_step - 1) / input_step * input_step;
                    // A short read of a small frame must not round a 2 KiB initial buffer up to 4 KiB.
                    // A bounded stream leaves both the read-ahead and the recycle() limit at their initial size.
                    if (!bound_buffers && !frame.control && size > initial_input - largest_frame_header
                        && wanted <= largest_input)
                    {
                        input_wanted = std::max(input_wanted, wanted);
                    }
                    for (auto offset = ready; offset < size;)
                    {
                        // A large remainder is read into the payload directly. A read through the buffer also takes
                        // what follows this frame, and a short one shows the transport that its input is drained.
                        const bool direct = size - offset >= std::max(input.size(), input_wanted);
                        cancellation.throw_if_cancelled();
                        const auto count = co_await read_input(
                            wire,
                            direct ? as_writable_bytes(std::span<char>(payload + offset, size - offset)) : read_space()
                        );
                        if (!count)
                        {
                            code = 1002;
                            break;
                        }
                        if (direct)
                        {
                            if (count != no_input)
                            {
                                offset += count;
                            }
                            continue;
                        }
                        received(count);
                        const auto part = std::min(size - offset, buffered());
                        std::copy_n(input_data() + input_begin, part, payload + offset);
                        input_begin += part;
                        offset += part;
                    }
                    if (code)
                    {
                        break;
                    }
                }
                if (frame.masked)
                {
                    apply_mask(payload, size, frame.key.data());
                }
                account_traffic(size);
                state.total += frame.control ? 0 : size;
                const std::string_view data(control_data);
                if (frame.opcode == 8)
                {
                    if (data.size() == 1)
                    {
                        invalid("invalid WebSocket close payload");
                    }
                    if (!data.empty())
                    {
                        const auto code = static_cast<std::uint16_t>(
                            static_cast<unsigned char>(data[0]) * 256 + static_cast<unsigned char>(data[1])
                        );
                        if (!valid_close_code(code))
                        {
                            invalid("invalid WebSocket peer close code");
                        }
                        if (!pace::detail::valid_utf8(data.substr(2)))
                        {
                            invalid("invalid UTF-8 close reason", 1007);
                        }
                        close_code = code;
                        close_reason = data.substr(2);
                    }
                    close_received = true;
                    if (!close_sent)
                    {
                        co_await wire.reply(8, data);
                        close_sent = true;
                    }
                    co_await wire.finish_close();
                    co_return receive_result<batch>{};
                }
                if (frame.opcode == 9)
                {
                    co_await wire.reply(10, data);
                    continue;
                }
                if (frame.opcode == 10)
                {
                    continue;
                }
                if (frame.final)
                {
                    const auto* text = std::get_if<std::string>(&result.payload);
                    if (text && !pace::detail::valid_utf8(*text))
                    {
                        invalid("invalid WebSocket text UTF-8", 1007);
                    }
                    // Return empty, oversized read-ahead storage before the application goes idle. A pipelined
                    // next frame keeps its bytes until read_space() can compact them.
                    if (trim_buffers && input.size() > input_wanted && buffered() == 0)
                    {
                        std::vector<std::byte>().swap(input);
                        input_begin = input_end = 0;
                    }
                    if constexpr (batch)
                    {
                        if (!direct_slot)
                        {
                            destination[filled] = std::exchange(assembled, {});
                        }
                        ++filled;
                        if (filled == destination.size() || !buffered() || !remaining)
                        {
                            co_return filled;
                        }
                        state = {};
                        continue;
                    }
                    else
                    {
                        co_return assembled;
                    }
                }
                state.fragmented = true;
            }
        }
        catch (const protocol_error& error)
        {
            if (!report)
            {
                throw;
            }
            failure = std::current_exception();
            code = error.close_code();
        }
        catch (...)
        {
            if (report)
            {
                transport.close();
            }
            throw;
        }
        if (report && code && upgraded && !close_sent)
        {
            try
            {
                const auto payload = close_payload(code, {});
                co_await wire.reply(8, payload);
                close_sent = true;
            }
            catch (...) // NOLINT(bugprone-empty-catch): best-effort close frame; the protocol error is rethrown
            {
                // The close frame is best effort; the protocol error is rethrown below.
            }
        }
        if (report)
        {
            transport.close();
        }
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        // EOF without a Close frame is still a protocol error. Resolve it
        // only after the best-effort Close, without unwinding to send it.
        if constexpr (with_result)
        {
            co_return result<receive_result<batch>>::failure(std::make_error_code(std::errc::protocol_error));
        }
        else
        {
            invalid("WebSocket EOF without a complete closing frame");
        }
    }
};

std::size_t detail::buffer_access::input_capacity(const stream& socket) noexcept
{
    return socket.impl_->input.capacity();
}

std::size_t detail::buffer_access::output_capacity(const stream& socket) noexcept
{
    return socket.impl_->output_capacity;
}

template <class T>
basic_stream<T>::basic_stream(T transport, role mode, limits bounds)
    : impl_(std::make_unique<implementation>(std::move(transport), mode, bounds))
{
}
template <class T>
basic_stream<T>::~basic_stream() = default;
template <class T>
basic_stream<T>::basic_stream(basic_stream&&) noexcept = default;
template <class T>
basic_stream<T>& basic_stream<T>::operator=(basic_stream&&) noexcept = default;

template <class T>
io_context& basic_stream<T>::context() const noexcept
{
    return impl_->transport.context();
}

template <class T>
bool basic_stream<T>::is_open() const noexcept
{
    return impl_ && impl_->transport.is_open() && !impl_->close_received;
}

template <class T>
void basic_stream<T>::close() noexcept
{
    if (impl_)
    {
        impl_->transport.close();
    }
}

template <class T>
std::string basic_stream<T>::selected_protocol() const
{
    return impl_->protocol;
}

template <class T>
std::optional<std::uint16_t> basic_stream<T>::peer_close_code() const
{
    return impl_->close_code;
}

template <class T>
std::string basic_stream<T>::peer_close_reason() const
{
    return impl_->close_reason;
}

template <class T>
task<void> basic_stream<T>::handshake(std::string host, std::string target, std::vector<std::string> protocols)
requires(!std::is_same_v<T, tunnel_transport>)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    auto& p = *impl_;
    typename implementation::operation operation(p);
    try
    {
        p.check_state(false);
        if (p.mode != role::client || p.upgraded)
        {
            throw std::logic_error("invalid WebSocket client handshake state");
        }
        if (host.empty() || !clean(host) || target.empty() || target.front() != '/' || !clean(target)
            || target.find('#') != std::string::npos)
        {
            throw std::invalid_argument("invalid WebSocket Host/target");
        }
        validate_protocols(protocols);
        std::array<unsigned char, 16> nonce{};
        pace::random_bytes(nonce);
        const auto key = base64(nonce);
        std::string request =
            "GET " + target + " HTTP/1.1\r\nHost: " + host
            + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key
            + "\r\n";
        if (!protocols.empty())
        {
            request += "Sec-WebSocket-Protocol: ";
            for (std::size_t i = 0; i < protocols.size(); ++i)
            {
                if (i)
                {
                    request += ", ";
                }
                request += protocols[i];
            }
            request += "\r\n";
        }
        request += "\r\n";
        if (request.size() > p.bounds.max_header_bytes)
        {
            throw std::invalid_argument("WebSocket upgrade request exceeds header limit");
        }
        co_await p.transport.write_all(as_bytes(request));
        const auto response = co_await p.read_head();
        if (!clean(response.first, true)
            || !(response.first == "HTTP/1.1 101" || response.first.starts_with("HTTP/1.1 101 "))
            || !contains_ci(response.get("Upgrade", true), "websocket")
            || !contains_ci(response.get("Connection", true), "upgrade")
            || response.get("Sec-WebSocket-Accept") != accept_key(key))
        {
            invalid("invalid WebSocket upgrade response");
        }
        if (response.has("Sec-WebSocket-Extensions"))
        {
            invalid("unrequested WebSocket extension");
        }
        const auto selected = response.get("Sec-WebSocket-Protocol");
        if (response.has("Sec-WebSocket-Protocol")
            && (selected.empty() || std::find(protocols.begin(), protocols.end(), selected) == protocols.end()))
        {
            invalid("server selected an unoffered WebSocket subprotocol");
        }
        p.protocol = selected;
        p.buffer_pending();
        p.upgraded = true;
    }
    catch (...)
    {
        close();
        throw;
    }
}

template <class T>
task<upgrade_request> basic_stream<T>::accept(
    std::vector<std::string> protocols,
    std::function<bool(const upgrade_request&)> authorize
)
requires(!std::is_same_v<T, tunnel_transport>)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    auto& p = *impl_;
    typename implementation::operation operation(p);
    std::exception_ptr failure;
    unsigned reject_status = 400;
    upgrade_request request;
    std::string key;
    try
    {
        p.check_state(false);
        if (p.mode != role::server || p.upgraded)
        {
            throw std::logic_error("invalid WebSocket server handshake state");
        }
        validate_protocols(protocols);
        const auto incoming = co_await p.read_head();
        if (!incoming.first.starts_with("GET ") || !incoming.first.ends_with(" HTTP/1.1"))
        {
            invalid("WebSocket requires HTTP/1.1 GET");
        }
        request.target = incoming.first.substr(4, incoming.first.size() - 13);
        if (request.target.empty() || request.target.front() != '/' || !clean(request.target)
            || request.target.find('#') != std::string::npos)
        {
            invalid("invalid WebSocket request target");
        }
        request.host = incoming.get("Host");
        request.origin = incoming.get("Origin");
        if (!http::multiplex_fields::valid_host_field(request.host))
        {
            invalid("missing/invalid WebSocket Host");
        }
        if (!contains_ci(incoming.get("Upgrade", true), "websocket")
            || !contains_ci(incoming.get("Connection", true), "upgrade"))
        {
            invalid("missing WebSocket upgrade headers");
        }
        if (incoming.get("Sec-WebSocket-Version") != "13")
        {
            reject_status = 426;
            invalid("unsupported WebSocket version");
        }
        key = incoming.get("Sec-WebSocket-Key");
        if (!valid_key(key))
        {
            invalid("invalid WebSocket key");
        }
        request.protocols = tokens(incoming.get("Sec-WebSocket-Protocol", true));
        for (std::size_t i = 0; i < request.protocols.size(); ++i)
        {
            for (std::size_t n = 0; n < i; ++n)
            {
                if (request.protocols[i] == request.protocols[n])
                {
                    invalid("duplicate offered WebSocket subprotocol");
                }
            }
        }
        if (authorize && !authorize(request))
        {
            reject_status = 403;
            invalid("WebSocket upgrade rejected by application", 1008);
        }
        for (const auto& protocol : protocols)
        {
            if (std::find(request.protocols.begin(), request.protocols.end(), protocol) != request.protocols.end())
            {
                p.protocol = protocol;
                break;
            }
        }
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure)
    {
        try
        {
            std::string response =
                "HTTP/1.1 " + std::to_string(reject_status) + " Rejected\r\nConnection: close\r\nContent-Length: 0\r\n";
            if (reject_status == 426)
            {
                response += "Sec-WebSocket-Version: 13\r\n";
            }
            response += "\r\n";
            co_await p.transport.write_all(as_bytes(response));
        }
        catch (...) // NOLINT(bugprone-empty-catch): best-effort rejection; the original error is rethrown
        {
            // The rejection response is best effort; the handshake failure is rethrown below.
        }
        close();
        std::rethrow_exception(failure);
    }
    try
    {
        std::string response =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "
            + accept_key(key) + "\r\n";
        if (!p.protocol.empty())
        {
            response += "Sec-WebSocket-Protocol: " + p.protocol + "\r\n";
        }
        response += "\r\n";
        co_await p.transport.write_all(as_bytes(response));
        p.buffer_pending();
        p.upgraded = true;
        co_return request;
    }
    catch (...)
    {
        close();
        throw;
    }
}

template <class T>
task<std::optional<message>> basic_stream<T>::receive()
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    return impl_->receive(*impl_, true);
}

template <class T>
task<std::size_t> basic_stream<T>::receive_batch(std::span<message> destination)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    return impl_->template receive<true>(*impl_, true, true, destination);
}

template <class T>
task<result<std::size_t>> basic_stream<T>::receive_batch(as_result_t, std::span<message> destination)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    return impl_->template receive<true, true>(*impl_, true, true, destination);
}

template <class T>
task<void> basic_stream<T>::send(message value, std::size_t fragment_bytes)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    return impl_->send(std::move(value), fragment_bytes);
}

template <class T>
task<void> basic_stream<T>::send_batch(std::span<const message> messages, std::size_t fragment_bytes)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    return impl_->send(messages, fragment_bytes);
}

template <class T>
task<void> basic_stream<T>::send_control(unsigned opcode, std::string payload)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    auto& p = *impl_;
    typename implementation::operation operation(p, implementation::writing);
    if (p.close_received)
    {
        throw std::logic_error("cannot send a control frame after WebSocket close");
    }
    try
    {
        p.check();
        if (opcode == 9 && p.close_sent)
        {
            throw std::logic_error("cannot ping after WebSocket close");
        }
        if (payload.size() > 125)
        {
            throw std::invalid_argument("WebSocket ping or pong payload exceeds 125 bytes");
        }
        if (!p.remaining)
        {
            p.remaining = p.turn_bytes;
            co_await p.transport.context().yield();
            p.check();
        }
        if (p.replying)
        {
            co_await p.yield_to_reply();
        }
        if (!p.close_received)
        {
            p.check();
            co_await p.frame(opcode, payload);
            p.account_traffic(payload.size());
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

template <class T>
task<void> basic_stream<T>::send_close(std::uint16_t code, std::string reason)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    auto& p = *impl_;
    typename implementation::operation operation(p, implementation::writing);
    try
    {
        p.check();
        if (p.replying)
        {
            co_await p.yield_to_reply();
        }
        if (!p.close_sent)
        {
            const auto payload = close_payload(code, reason);
            co_await p.frame(8, payload);
            p.close_sent = true;
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

template <class T>
task<bool> basic_stream<T>::close_gracefully(std::uint16_t code, std::string reason, std::chrono::milliseconds linger)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from WebSocket stream");
    }
    if (linger.count() < 0)
    {
        throw std::invalid_argument("negative WebSocket close linger");
    }
    auto& p = *impl_;
    typename implementation::operation operation(p);
    if (p.close_received)
    {
        close();
        co_return true;
    }
    bool expired = false;
    io_context::timer_handle deadline;
    try
    {
        p.check();
        const auto payload = close_payload(code, reason);
        deadline = p.transport.context().call_after(
            linger,
            [&]
            {
                expired = true;
                p.transport.close();
            }
        );
        if (!p.close_sent)
        {
            co_await p.frame(8, payload);
            p.close_sent = true;
        }
        while (!p.close_received)
        {
            (void)co_await p.receive(p, false, false);
        }
    }
    catch (...)
    {
        close();
        if (!expired)
        {
            throw;
        }
    }
    close();
    co_return p.close_received;
}

// The upgraded parser keeps its read-ahead and negotiated limits. Only the adapter uses the
// duplex transport view and serializes frame output (the reader can also write a pong or close).
template <class T>
struct message_stream<T>::state
{
    basic_stream<T> socket;
    basic_stream<T>::implementation& ws;
    decltype(relay_access::endpoint(std::declval<T&>())) transport;
    pace::detail::reactor_signal writable;
    bool reading = false, writing = false, frame_busy = false;
    bool read_fin = false, write_fin = false;
    message pending;
    std::size_t offset = 0;

    explicit state(basic_stream<T>&& stream)
        : socket(std::move(stream))
        , ws(*socket.impl_)
        , transport(relay_access::endpoint(ws.transport))
        , writable(socket.context())
    {
    }

    void close() noexcept
    {
        transport.close();
        writable.notify();
    }

    task<void> finish_close()
    {
        close();
        co_return;
    }

    task<void> frame(unsigned opcode, std::string_view payload)
    {
        while (frame_busy)
        {
            ws.check();
            co_await writable.wait();
        }
        ws.check();
        if (opcode == 8 && ws.close_sent)
        {
            co_return;
        }
        if (ws.close_sent || (ws.close_received && opcode != 8))
        {
            throw std::system_error(std::make_error_code(std::errc::broken_pipe));
        }
        frame_busy = true;
        try
        {
            co_await ws.write_frame(transport, opcode, payload, true);
            ws.finish_write();
            ws.close_sent |= opcode == 8;
        }
        catch (...)
        {
            frame_busy = false;
            close();
            throw;
        }
        frame_busy = false;
        writable.notify();
    }

    task<void> reply(unsigned opcode, std::string_view payload)
    {
        return frame(opcode, payload);
    }

    // Both logical directions finished. Send the RFC close after all data and EOF frames.
    task<void> finish_if_duplex_eof()
    {
        if (read_fin && write_fin && !ws.close_sent)
        {
            co_await frame(8, close_payload(1000, {}));
        }
    }
};

template <class T>
message_stream<T>::message_stream(basic_stream<T>&& socket)
{
    if (!socket.impl_ || socket.impl_->busy || socket.impl_->close_sent || socket.impl_->close_received)
    {
        throw std::logic_error("message_stream requires an idle open WebSocket");
    }
    socket.impl_->check();
    context_ = &socket.context();
    state_ = std::make_unique<state>(std::move(socket));
}

template <class T>
message_stream<T>::~message_stream() = default;
template <class T>
message_stream<T>::message_stream(message_stream&&) noexcept = default;
template <class T>
message_stream<T>& message_stream<T>::operator=(message_stream&&) noexcept = default;

template <class T>
io_context& message_stream<T>::context() const noexcept
{
    return *context_;
}

template <class T>
void message_stream<T>::close() noexcept
{
    if (state_)
    {
        state_->close();
    }
}

template <class T>
auto message_stream<T>::checked_state() const -> state&
{
    if (!state_ || io_context::current() != context_)
    {
        throw std::logic_error("WebSocket message stream must run on its owning context");
    }
    return *state_;
}

template <class T>
task<std::size_t> message_stream<T>::read_some(std::span<std::byte> bytes)
{
    auto& s = checked_state();
    if (bytes.empty())
    {
        throw std::invalid_argument("WebSocket read requires a nonempty buffer");
    }
    net::pending_operation guard(s.reading, "another WebSocket read is pending");
    if (s.read_fin)
    {
        co_return 0;
    }
    s.ws.check();
    try
    {
        while (s.offset == payload_view(s.pending).size())
        {
            auto value = co_await s.ws.receive(s);
            if (!value || (value->type() == message_type::text && payload_view(*value).empty()))
            {
                s.read_fin = true;
                co_await s.finish_if_duplex_eof();
                co_return 0;
            }
            s.ws.recycle(s.pending);
            s.pending = std::move(*value);
            s.offset = 0;
        }
        const auto rest = payload_view(s.pending).substr(s.offset);
        const auto part = as_bytes(rest).first(std::min(bytes.size(), rest.size()));
        std::copy(part.begin(), part.end(), bytes.begin());
        const auto count = part.size();
        s.offset += count;
        if (s.ws.bound_buffers && count == rest.size())
        {
            s.ws.recycle(s.pending);
            s.pending.payload.template emplace<std::string>();
            s.offset = 0;
        }
        co_return count;
    }
    catch (...)
    {
        close();
        throw;
    }
}

template <class T>
task<void> message_stream<T>::write_all(std::span<const std::byte> bytes)
{
    auto& s = checked_state();
    net::pending_operation guard(s.writing, "another WebSocket write is pending");
    s.ws.check();
    if (s.write_fin)
    {
        throw std::system_error(std::make_error_code(std::errc::broken_pipe));
    }
    // A complete single-frame message fits both limits; arbitrary writes can span many messages.
    while (!bytes.empty())
    {
        const auto part = bytes.first(std::min(bytes.size(), s.ws.bounds.max_frame_bytes));
        co_await s.frame(2, as_string_view(part));
        bytes = bytes.subspan(part.size());
    }
}

template <class T>
task<void> message_stream<T>::shutdown_write()
{
    auto& s = checked_state();
    net::pending_operation guard(s.writing, "another WebSocket write is pending");
    if (!s.write_fin && !s.ws.close_received)
    {
        co_await s.frame(1, {});
        s.write_fin = true;
        co_await s.finish_if_duplex_eof();
    }
}

namespace
{
using connect_handler = tunneled_handler;

std::vector<std::string> connect_protocols(const http::header_map& fields)
{
    std::vector<std::string> protocols;
    for (const auto& field : fields)
    {
        if (iequals(field.name, "sec-websocket-protocol"))
        {
            visit_tokens(field.value, [&](std::string_view item) { protocols.emplace_back(item); });
        }
    }
    validate_protocols(protocols);
    return protocols;
}

// Runs `handle` with the stream and closes it; for an extended CONNECT stream, an abortive close resets the stream.
task<void> run_session(const connect_handler& handle, basic_stream<tunnel_transport>& socket, const bool* aborted)
{
    std::exception_ptr failure;
    try
    {
        co_await handle(socket);
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    socket.close();
    if (aborted && *aborted)
    {
        throw tunnel_cancelled{};
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

task<void> accept_connect_stream(
    const connect_handler& handle,
    const std::vector<std::string>& protocols,
    const std::function<bool(const upgrade_request&)>& authorize,
    limits bounds,
    http::request request,
    http::body_reader& reader,
    http::body_writer& writer
)
{
    if (request.method != "CONNECT" || request.connect_protocol != "websocket"
        || request.header("sec-websocket-version") != "13")
    {
        http::response rejected;
        rejected.status = 400;
        co_await writer.start(std::move(rejected), 0);
        co_return;
    }
    upgrade_request
        offered{request.target, std::string(request.header("host")), std::string(request.header("origin")), {}};
    try
    {
        offered.protocols = connect_protocols(request.headers);
    }
    catch (const std::exception&)
    {
        offered.target.clear();
    }
    if (offered.target.empty() || (authorize && !authorize(offered)))
    {
        http::response rejected;
        rejected.status = offered.target.empty() ? 400 : 403;
        co_await writer.start(std::move(rejected), 0);
        co_return;
    }
    std::string selected;
    http::response response;
    response.content_type.clear();
    for (const auto& protocol : protocols)
    {
        if (std::find(offered.protocols.begin(), offered.protocols.end(), protocol) != offered.protocols.end())
        {
            response.headers.push_back({"sec-websocket-protocol", protocol});
            selected = protocol;
            break;
        }
    }
    co_await writer.start(std::move(response));
    auto cancellation = co_await this_task::cancellation();
    bool aborted = false;
    tunnel_transport transport(
        reader,
        [&writer](std::string_view bytes) { return writer.write(bytes); },
        {},
        aborted,
        std::move(selected),
        std::move(cancellation)
    );
    basic_stream<tunnel_transport> socket(std::move(transport), role::server, bounds);
    co_await run_session(handle, socket, &aborted);
}

task<void> reject(http::body_writer& writer, unsigned status, bool http1)
{
    http::response rejected;
    rejected.status = status;
    if (status == 426)
    {
        rejected.headers.push_back({"Sec-WebSocket-Version", "13"});
        if (http1)
        {
            // RFC 9110 section 15.5.22: a 426 names the protocol to upgrade to.
            rejected.headers.push_back({"Upgrade", "websocket"});
        }
    }
    co_await writer.start(std::move(rejected), 0);
}

// The value of the field `name`, which must appear at most once; nullopt when it appears more often.
std::optional<std::string_view> single_field(const http::header_map& fields, std::string_view name)
{
    std::optional<std::string_view> result = std::string_view{};
    bool found = false;
    for (const auto& field : fields)
    {
        if (iequals(field.name, name))
        {
            if (std::exchange(found, true))
            {
                return std::nullopt;
            }
            result = field.value;
        }
    }
    return result;
}

// Whether a field line named `name` lists `value` as one of its comma-separated tokens. Throws protocol_error for a
// list that is not made of tokens.
bool lists_token(const http::header_map& fields, std::string_view name, std::string_view value)
{
    return std::any_of(
        fields.begin(),
        fields.end(),
        [&](const auto& field) { return iequals(field.name, name) && contains_ci(field.value, value); }
    );
}

// The RFC 6455 opening handshake of a GET on an HTTP/1.1 server: validates it as basic_stream::accept does, answers
// 101 through the server's takeover, and runs `handle` on the switched connection.
task<void> accept_upgrade(
    const connect_handler& handle,
    const std::vector<std::string>& protocols,
    const std::function<bool(const upgrade_request&)>& authorize,
    limits bounds,
    http::request request,
    http::body_writer& writer
)
{
    const bool http1 = request.version.starts_with("HTTP/1.");
    unsigned status = 400;
    std::string_view key;
    upgrade_request offered;
    try
    {
        const auto version = single_field(request.headers, "sec-websocket-version");
        const auto challenge = single_field(request.headers, "sec-websocket-key");
        const auto origin = single_field(request.headers, "origin");
        const auto length = request.header("content-length");
        const bool upgrade = request.version == "HTTP/1.1" && request.body.empty() && !request.chunked
                             && request.header("transfer-encoding").empty() && (length.empty() || length == "0")
                             && lists_token(request.headers, "upgrade", "websocket")
                             && lists_token(request.headers, "connection", "upgrade") && version && challenge && origin;
        if (upgrade && *version != "13")
        {
            status = 426;
        }
        else if (upgrade && valid_key(*challenge))
        {
            key = *challenge;
            if (authorize)
            {
                offered.target = request.target;
                offered.host = request.header("host");
                offered.origin = *origin;
            }
            offered.protocols = connect_protocols(request.headers);
            status = 0;
        }
    }
    catch (const std::exception&)
    {
        status = 400;
    }
    if (!status && authorize && !authorize(offered))
    {
        status = 403;
    }
    if (status)
    {
        co_await reject(writer, status, http1);
        co_return;
    }
    http::response switching;
    switching.status = 101;
    switching.content_type.clear();
    switching.headers.reserve(2);
    switching.headers.push_back({"Upgrade", "websocket"});
    switching.headers.push_back({"Sec-WebSocket-Accept", accept_key(key)});
    std::string selected;
    for (const auto& protocol : protocols)
    {
        if (std::find(offered.protocols.begin(), offered.protocols.end(), protocol) != offered.protocols.end())
        {
            switching.headers.push_back({"Sec-WebSocket-Protocol", protocol});
            selected = protocol;
            break;
        }
    }
    // The session can outlive its opening handshake by hours.
    request.headers = {};
    auto upgraded = co_await writer.accept_tunnel(std::move(switching));
    tunnel_transport transport(std::move(upgraded), std::move(selected));
#if defined(__linux__)
    tunnel_transport::session_watch session{co_await current_token{}};
    transport.session = &session;
#endif
    basic_stream<tunnel_transport> socket(std::move(transport), role::server, bounds);

    // A switched HTTP/1 connection has no extended CONNECT abort
    // state. Close the tunnel here on both return and stack unwinding.
    struct session_guard
    {
        tunneled_stream& stream;

        explicit session_guard(tunneled_stream& socket)
            : stream(socket)
        {
        }

        session_guard(const session_guard&) = delete;
        session_guard& operator=(const session_guard&) = delete;
        session_guard(session_guard&&) = delete;
        session_guard& operator=(session_guard&&) = delete;

        ~session_guard()
        {
            stream.close();
        }
    } guard{socket};

    co_await handle(socket);
}

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
template <class RequestStream, class Connection>
task<void> connect_stream(
    Connection& connection,
    std::string target,
    connect_handler handle,
    std::vector<std::string> protocols,
    limits bounds
)
{
    validate_protocols(protocols);
    if (!handle || target.empty() || target.front() != '/' || !clean(target) || target.find('#') != std::string::npos)
    {
        throw std::invalid_argument("invalid extended CONNECT WebSocket request");
    }
    http::request request;
    request.method = "CONNECT";
    request.target = std::move(target);
    request.connect_protocol = "websocket";
    request.headers.push_back({"sec-websocket-version", "13"});
    if (!protocols.empty())
    {
        std::string list;
        for (const auto& protocol : protocols)
        {
            if (!list.empty())
            {
                list += ", ";
            }
            list += protocol;
        }
        request.headers.push_back({"sec-websocket-protocol", std::move(list)});
    }
    channel<std::string> outgoing(this_context(), 1);
    RequestStream body;
    body.upload = [&]() -> task<std::string>
    {
        auto chunk = co_await outgoing.receive();
        co_return chunk ? std::move(*chunk) : std::string{};
    };
    body.receive = [&](const http::response& response, http::body_reader& reader) -> task<void>
    {
        if (response.status >= 300 || response.headers.contains("sec-websocket-extensions"))
        {
            throw protocol_error(
                1002,
                "invalid extended CONNECT WebSocket response (status " + std::to_string(response.status) + ")"
            );
        }
        const auto selected = connect_protocols(response.headers);
        if (selected.size() > 1
            || (!selected.empty()
                && std::find(protocols.begin(), protocols.end(), selected.front()) == protocols.end()))
        {
            invalid("server selected an unoffered WebSocket subprotocol");
        }
        const auto send = [&](std::string_view bytes) -> task<void> { co_await outgoing.send(std::string(bytes)); };
        auto cancellation = co_await this_task::cancellation();
        bool aborted = false;
        tunnel_transport transport(
            reader,
            send,
            [&] { outgoing.close(); },
            aborted,
            selected.empty() ? std::string{} : selected.front(),
            std::move(cancellation)
        );
        basic_stream<tunnel_transport> socket(std::move(transport), role::client, bounds);
        co_await handle(socket);
        socket.close();
        if (aborted)
        {
            throw tunnel_cancelled{};
        }
    };
    try
    {
        (void)co_await connection.request(std::move(request), std::move(body));
    }
    catch (const tunnel_cancelled&)
    {
        co_return;
    }
}
#endif
} // namespace

http::handler accept_handler(
    tunneled_handler handle,
    std::vector<std::string> protocols,
    std::function<bool(const upgrade_request&)> authorize,
    limits bounds
)
{
    if (!handle)
    {
        throw std::invalid_argument("WebSocket needs a handler");
    }
    validate_protocols(protocols);
    return [handle = std::move(handle),
            protocols = std::move(protocols),
            authorize = std::move(authorize),
            bounds](http::request request, http::body_reader& reader, http::body_writer& writer) -> task<void>
    {
        if (request.method == "GET")
        {
            return accept_upgrade(handle, protocols, authorize, bounds, std::move(request), writer);
        }
        return accept_connect_stream(handle, protocols, authorize, bounds, std::move(request), reader, writer);
    };
}

#ifdef PACE_HAS_HTTP2
task<void> connect(
    http2::connection& connection,
    std::string target,
    tunneled_handler handle,
    std::vector<std::string> protocols,
    limits bounds
)
{
    return connect_stream<http::request_stream>(
        connection,
        std::move(target),
        std::move(handle),
        std::move(protocols),
        bounds
    );
}
#endif

#ifdef PACE_HAS_HTTP3
task<void> connect(
    http3::connection& connection,
    std::string target,
    tunneled_handler handle,
    std::vector<std::string> protocols,
    limits bounds
)
{
    return connect_stream<http::request_stream>(
        connection,
        std::move(target),
        std::move(handle),
        std::move(protocols),
        bounds
    );
}
#endif

template class basic_stream<tunnel_transport>;

template class message_stream<tcp::stream>;
#ifdef PACE_HAS_TLS
template class message_stream<tls::stream>;
#endif
template class basic_stream<tcp::stream>;
#ifdef PACE_HAS_PROXY
task<basic_stream<proxy::stream>> connect(
    tcp::endpoint peer,
    std::string authority,
    proxy::connect_options options,
    std::string target,
    std::vector<std::string> protocols,
    limits bounds
)
{
    auto work = [&]() -> task<basic_stream<proxy::stream>>
    {
        auto transport = co_await options.proxy.get().connect({std::move(peer.address), peer.port}, options.client);
        co_return co_await upgrade(
            std::move(transport),
            std::move(authority),
            std::move(target),
            std::move(protocols),
            bounds
        );
    };
    co_return co_await net::client_operation(options.client, work());
}

template class basic_stream<proxy::stream>;
template class message_stream<proxy::stream>;
#endif
#ifdef PACE_HAS_TLS
template class basic_stream<tls::stream>;
#endif
} // namespace pace::websocket
