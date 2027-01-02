#include <pace/http2/protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/date.hpp"
#include "http/dispatch.hpp"
#include "http/header_storage.hpp"
#include "http/response_head_cache.hpp"
#include "http/serve_group.hpp"
#include "http/url.hpp"
#include "http2/pool.hpp"
#include "http2/serve.hpp"
#include "net/proxy_protocol.hpp"
#include "net/socket_result.hpp"
#include "runtime/idle_cache.hpp"
#include "runtime/owned_wait.hpp"
#include "runtime/resource_limits.hpp"
#include "runtime/socket_io.hpp"
#ifdef PACE_HAS_TLS
#include "tls/protocol_driver.hpp"
#endif
#ifdef PACE_HAS_HTTP2
#include "http/multiplex_fields.hpp"
#include "http2/native.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
#include <ctime>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/uio.h>
#endif

namespace pace::http2
{
namespace
{
class tcp_driver
{
public:
    static constexpr std::size_t read_size = std::size_t{64} * 1024;
    static constexpr std::size_t max_buffers = 16;
    wire::output_batch output;

    explicit tcp_driver(tcp::stream& stream)
        : stream_(stream)
        , share_input_(pace::detail::limits_for(stream.context().profile()).share_http2_read_buffer)
    {
        output.synchronous_write = true;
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

    // The pump consumes the returned span synchronously. Move the spare out while it is in use
    // so a reentrant read on another connection cannot overwrite bytes still being parsed.
    std::optional<std::span<const char>> read()
    {
        check();
        if (!input_)
        {
            if (share_input_)
            {
                input_ = std::move(spare_input);
            }
            if (!input_)
            {
                input_ = std::make_unique_for_overwrite<char[]>(read_size);
            }
        }
        for (;;)
        {
            const auto count = ::recv(native_handle(), input_.get(), static_cast<int>(read_size), 0);
            if (count >= 0)
            {
                return std::span<const char>(input_.get(), static_cast<std::size_t>(count));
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

    void release_input() noexcept
    {
        if (share_input_)
        {
            spare_input = std::move(input_);
        }
    }

    std::size_t write(std::size_t offset)
    {
        check();
        // POSIX guarantees at least 16 iovecs per sendmsg.
        std::array<std::string_view, max_buffers> parts;
        auto count_parts = output.buffers(offset, parts);
#ifdef _WIN32
        std::array<WSABUF, max_buffers> buffers; // NOLINT(cppcoreguidelines-pro-type-member-init): filled below.
#else
        std::array<iovec, max_buffers> buffers; // NOLINT(cppcoreguidelines-pro-type-member-init): filled below.
#endif
        for (std::size_t i = 0; i < count_parts; ++i)
        {
            auto* bytes = const_cast<char*>(parts[i].data()); // Socket send APIs borrow read-only storage.
#ifdef _WIN32
            const auto size = std::min<std::size_t>(parts[i].size(), INT_MAX);
            buffers[i] = {static_cast<ULONG>(size), bytes};
            if (size < parts[i].size())
            {
                count_parts = i + 1;
            }
#else
            buffers[i] = {bytes, parts[i].size()};
#endif
        }
        for (;;)
        {
#ifdef _WIN32
            DWORD sent = 0;
            const auto status =
                ::WSASend(native_handle(), buffers.data(), static_cast<DWORD>(count_parts), &sent, 0, nullptr, nullptr);
            const auto count = status == 0 ? static_cast<std::int64_t>(sent) : -1;
#else
            msghdr message{};
            message.msg_iov = buffers.data();
            message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(count_parts);
            int flags = 0;
#if defined(MSG_NOSIGNAL)
            flags = MSG_NOSIGNAL;
#endif
            const auto count = ::sendmsg(native_handle(), &message, flags);
#endif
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
    const bool share_input_;
    std::unique_ptr<char[]> input_;
    static inline thread_local std::unique_ptr<char[]> spare_input;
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

// The TLS writer owns sealed records while an asynchronous socket send
// is pending. Share one empty framing buffer between such writes.
struct framing_spare final : pace::detail::idle_cache
{
    std::string bytes;
    bool recent = false;

    framing_spare() noexcept
        : idle_cache(trim)
    {
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& spare = static_cast<framing_spare&>(entry);
        if (std::exchange(spare.recent, false) && spare.bytes.capacity() > wire::default_frame_size / 4)
        {
            return true;
        }
        std::string{}.swap(spare.bytes);
        return false;
    }

    void recycle(wire::output_batch& output)
    {
        output.bytes.clear();
        output.bodies.clear();
        output.payload_bytes = output.retained_capacity = 0;
        if (output.bytes.capacity() > bytes.capacity() && output.bytes.capacity() <= 2 * wire::write_budget)
        {
            bytes.swap(output.bytes);
            recent = true;
            watch();
        }
        std::string{}.swap(output.bytes);
    }
};

thread_local framing_spare spare_framing;

// A client connection may wait from separate operations with distinct tokens.
struct client_signal
{
    explicit client_signal(io_context& io)
        : ready(io, 1)
    {
    }

    void notify()
    {
        (void)ready.try_send(true);
    }

    task<void> wait()
    {
        (void)co_await ready.receive();
    }

    channel<bool> ready;
};

// Only drive_server waits here. Its TLS pump and every source of notifications
// live on one context and the pump inherits a single transport group token.
// Subscribe on the first suspension and keep the subscription through the join.
class server_signal
{
    struct waiter
    {
        server_signal& signal;
        task<void>::handle_type continuation{};
        std::error_code error;

        explicit waiter(server_signal& owner) noexcept
            : signal(owner)
        {
        }

        waiter(const waiter&) = delete;
        waiter& operator=(const waiter&) = delete;

        ~waiter()
        {
            if (signal.waiting_ == this)
            {
                signal.waiting_ = nullptr;
            }
        }

        bool await_ready() const
        {
            return false;
        }

        bool await_suspend(task<void>::handle_type handle)
        {
            if (io_context::current() != &signal.io_ || signal.waiting_)
            {
                throw std::logic_error("invalid HTTP/2 TLS pump wait");
            }
            continuation = handle;
            const auto& token = handle.promise().cancellation;
            token.throw_if_cancelled();
            if (signal.io_.stopped())
            {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
            }
            if (std::exchange(signal.pending_, false))
            {
                return false;
            }
            if (!signal.subscription_)
            {
                signal.subscribe(token);
            }
            signal.waiting_ = this;
            return true;
        }

        void await_resume() const
        {
            if (error)
            {
                throw std::system_error(error);
            }
            // A notification can win before the cancellation callback runs.
            // Keep the token check previously made on return from wait_driver.
            continuation.promise().cancellation.throw_if_cancelled();
        }
    };

    io_context& io_;
    waiter* waiting_ = nullptr;
    bool pending_ = false;

    // Shutdown claims a parked receive before I/O cancellations, as it does
    // for channel. A deadline that only just elapsed must not change that
    // result. A notification already enqueued still checks its own token.
    struct subscription final : remote_access::listener
    {
        server_signal& signal;
        io_context::cancellation_handle registration;

        subscription(server_signal& owner, const cancellation_token& token)
            : signal(owner)
            , registration(
                  remote_access::on_cancel_or_stop(
                      owner.io_,
                      token,
                      [&owner](std::error_code reason) { owner.notify(reason); }
                  )
              )
        {
            notify = [](remote_access::listener& listener) noexcept
            {
                auto& target = static_cast<subscription&>(listener).signal;
                if (io_context::current() == &target.io_)
                {
                    target.notify(std::make_error_code(std::errc::operation_canceled));
                }
            };
        }
    };

    std::shared_ptr<subscription> subscription_;

    void subscribe(const cancellation_token& token)
    {
        auto observer = std::make_shared<subscription>(*this, token);
        if (!remote_access::listen(*remote_access::anchor_of(io_), observer))
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        subscription_ = std::move(observer);
    }

public:
    explicit server_signal(io_context& io)
        : io_(io)
    {
    }

    ~server_signal() = default;
    server_signal(const server_signal&) = delete;
    server_signal& operator=(const server_signal&) = delete;

    void notify(std::error_code reason = {})
    {
        // Claim this wait before queueing it. Another notification before
        // resumption belongs to the next wait, just like a one-slot channel.
        if (auto* current = std::exchange(waiting_, nullptr))
        {
            current->error = reason;
            scheduler_access::schedule(io_, current->continuation);
        }
        else if (!reason)
        {
            pending_ = true;
        }
    }

    waiter wait() noexcept
    {
        return waiter(*this);
    }
};

template <class Transport, bool server = false>
class tunnel_driver
{
public:
    static constexpr std::size_t read_size = 0;

    static constexpr bool gathered =
        requires(Transport& stream, std::span<const std::string_view> parts) { stream.write_parts(parts); };
    std::conditional_t<gathered, wire::output_batch, std::string> output;

    explicit tunnel_driver(Transport& stream)
        : stream_(stream)
        , ready_(stream.context())
    {
        if constexpr (server && gathered)
        {
            output.fit_data_to_write = true;
            // A readiness writer often completes inline. On low-memory
            // reactors return this storage to the worker even in that case.
            // Completion backends already share the suspended writer's buffer.
            const auto& io = stream.context();
            trim_framing_ = pace::detail::limits_for(io.profile()).trim_http2_buffers
                            && (io.backend() == io_backend::epoll || io.backend() == io_backend::kqueue);
        }
    }

    task_group* group = nullptr;

    void notify()
    {
        ready_.notify();
    }

    auto wait()
    {
        return ready_.wait();
    }

    // The server pump already yields after accepting a nonempty batch.
    // Run a parked small write on its return, after previously queued work.
    void resume_write()
    requires(server && gathered)
    {
        if (writer_.active && writer_.parked)
        {
            resume(writer_);
        }
    }

    task<void> finish_write()
    {
        while (writer_.active)
        {
            progress();
            co_await wait();
        }
        progress();
    }

    bool read_allowed() const noexcept
    {
        return true;
    }

    bool write_allowed() const noexcept
    {
        return !writer_.active;
    }

    bool write_wait() const noexcept
    {
        return writer_.active;
    }

    bool drained() const noexcept
    {
        return !writer_.active;
    }

    bool progress()
    {
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
        return false;
    }

    bool start_read()
    {
        if (!plain_ && !reader_.active)
        {
            submit(reader_, read_input());
        }
        return plain_.has_value();
    }

    std::optional<std::span<const char>> read()
    {
        start_read();
        return std::exchange(plain_, std::nullopt);
    }

    void release_input() noexcept
    {
        // The transport owns the view until the next read.
    }

    std::size_t write(std::size_t offset)
    {
        // The driver owns the batch through the task group's join, even when the pump unwinds.
        // The pump can continue reading while a transport write is suspended.
        if constexpr (gathered)
        {
            if constexpr (server)
            {
                // A new worker is scheduled, not resumed inline. Never let it
                // inherit a producer view, even if the previous worker stopped.
                if (!offset && !writer_.parked)
                {
                    output.finish_borrow(0);
                }
            }
            const auto prefix = output.write_prefix(offset, parts_);
            submit(writer_, stream_.write_parts(prefix.parts));
            if constexpr (server)
            {
                if (!offset && output.synchronous_write)
                {
                    // The parked TLS worker has sealed this prefix. Own any tail
                    // that did not fit the scatter list or the write budget.
                    const bool borrowed = output.finish_borrow(prefix.size);
                    // The TLS task has consumed a fully sealed borrowed batch.
                    // Keep the plaintext intact in all other cases.
                    if (borrowed && (writer_.active || trim_framing_) && prefix.size == output.size()
                        && prefix.size <= output.inline_limit && output.bytes.capacity() > wire::default_frame_size / 4)
                    {
                        spare_framing.recycle(output);
                    }
                }
            }
            return prefix.size;
        }
        else
        {
            const auto part = std::string_view(output).substr(offset, std::size_t{16} * 1024);
            submit(writer_, stream_.write_all(as_bytes(part)));
            return part.size();
        }
    }

private:
    Transport& stream_;
    std::array<std::string_view, gathered ? 64 : 0> parts_;
    std::conditional_t<server, server_signal, client_signal> ready_;
    static constexpr std::size_t read_limit = std::size_t{16} * 1024;
    static constexpr bool borrows_input = requires(Transport& stream) { stream.read_view(read_limit); };
    std::array<char, borrows_input ? 0 : read_limit> input_{};
    bool trim_framing_ = false;
    std::optional<std::span<const char>> plain_;
    std::exception_ptr failure_;

    // One group child per direction. Between operations it is parked here and the pump
    // can resume it inline. Only a transport suspension needs a later wakeup.
    struct worker
    {
        task<void> next;
        std::coroutine_handle<> parked{};
        bool active = false;
        bool inline_call = false;

        bool await_ready() const noexcept
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> continuation) noexcept
        {
            parked = continuation;
        }

        void await_resume() const noexcept
        {
        }
    };

    worker reader_, writer_;

    static void resume(worker& slot)
    {
        slot.inline_call = true;
        std::exchange(slot.parked, {}).resume();
        slot.inline_call = false;
    }

    void submit(worker& slot, task<void> work)
    {
        group->token().throw_if_cancelled();
        slot.active = true;
        slot.next = std::move(work);
        if (slot.parked)
        {
            resume(slot);
        }
        else
        {
            (void)group->spawn(run(slot));
        }
    }

    task<void> run(worker& slot)
    {
        try
        {
            const auto token = co_await this_task::cancellation();
            auto cancellation = stream_.context().on_cancel(
                token,
                [&](std::error_code)
                {
                    if (auto handle = std::exchange(slot.parked, {}))
                    {
                        scheduler_access::schedule(stream_.context(), handle);
                    }
                }
            );
            while (slot.active && !token.cancelled())
            {
                if constexpr (server && gathered)
                {
                    if (&slot == &writer_)
                    {
                        // Borrowed DATA must be sealed in this pump turn. Owned batches
                        // can still let other ready connections read first.
                        if (slot.inline_call && output.bodies.empty()
                            && output.size() <= std::min<std::size_t>(output.inline_limit, wire::default_frame_size))
                        {
                            // The pump owns these bytes until the writer finishes.
                            // It can wake us directly after its own fairness turn.
                            co_await slot;
                            // Match yield's failure semantics even if cancellation
                            // arrives between the pump's check and this resume.
                            token.throw_if_cancelled();
                            if (stream_.context().stopped())
                            {
                                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
                            }
                        }
                        else if (std::ranges::none_of(output.bodies, &wire::output_batch::body::borrowed))
                        {
                            co_await stream_.context().yield();
                        }
                    }
                }
                co_await std::move(slot.next);
                slot.active = false;
                if (!slot.inline_call)
                {
                    notify();
                }
                if (token.cancelled() || stream_.context().stopped())
                {
                    break;
                }
                if constexpr (server && gathered)
                {
                    if (&slot == &writer_)
                    {
                        // Only a parked worker resumes inline. A smaller negotiated
                        // record limit may suspend write_impl with plaintext pending.
                        output.inline_limit = stream_.inline_write_limit();
                        output.synchronous_write = output.inline_limit >= wire::write_budget;
                    }
                }
                co_await slot;
            }
        }
        catch (...)
        {
            failure_ = std::current_exception();
        }
        slot.active = false;
        notify();
    }

    task<void> read_input()
    {
        if constexpr (borrows_input)
        {
            plain_ = as_string_view(co_await stream_.read_view(std::size_t{64} * 1024));
        }
        else
        {
            const auto count = co_await stream_.read_some(as_writable_bytes(input_));
            plain_ = std::span(input_).first(count);
        }
    }
};

template <bool server = false, class Stream, class Run>
task<void> drive_transport(Stream& transport, Run run)
{
#ifdef PACE_HAS_TLS
    if constexpr (std::same_as<Stream, tls::stream>)
    {
        auto duplex = relay_access::endpoint(transport);
        tunnel_driver<decltype(duplex), server> driver(duplex);
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                driver.group = &group;
                co_await run(driver);
                group.cancel();
            }
        );
    }
    else
#endif
    {
        auto driver = driver_for(transport);
        co_await run(driver);
    }
}

template <class Driver>
void wake_driver(io_context& io, Driver& driver)
{
    if constexpr (requires { driver.notify(); })
    {
        driver.notify();
    }
    else
    {
        socket_completion_access::interrupt_reader(io, driver.native_handle());
    }
}

bool valid_value(std::string_view value)
{
    // RFC 9113 section 8.2.1 applies to sent fields and trailers too.
    return http::multiplex_fields::valid_field_value(value);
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

void normalize_outbound_field(std::string& name, std::string_view value, field_kind kind)
{
    // Map valid token bytes to their lowercase spelling. NUL is never
    // a token byte and marks invalid input without another table lookup.
    static constexpr auto folded = []
    {
        std::array<char, 256> bytes{};
        for (unsigned i = 0; i < bytes.size(); ++i)
        {
            if (http::multiplex_fields::token_characters[i])
            {
                bytes[i] = ascii::to_lower(static_cast<char>(i));
            }
        }
        return bytes;
    }();
    for (auto& c : name)
    {
        const auto byte = folded[static_cast<unsigned char>(c)];
        if (byte == '\0')
        {
            throw std::invalid_argument("invalid HTTP/2 header");
        }
        c = byte;
    }
    if (name.empty() || !valid_value(value) || forbidden(name)
        || (name == "te" && (kind != field_kind::request || !ascii::iequals(value, "trailers")))
        || (kind == field_kind::trailer && (name == "content-length" || name == "host")))
    {
        throw std::invalid_argument("invalid HTTP/2 header");
    }
}

void add_headers(fields& target, const fields& source, const limits& bounds, field_kind kind)
{
    const bool trailers = kind == field_kind::trailer;
    std::size_t total = 0;
    for (const auto& item : target)
    {
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::invalid_argument("HTTP/2 outbound header limit");
        }
        total += 32; // RFC 9113 SETTINGS_MAX_HEADER_LIST_SIZE accounting.
        if (!valid_value(item.value) || item.name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - item.name.size())
        {
            throw std::invalid_argument("HTTP/2 outbound header limit");
        }
        total += item.name.size() + item.value.size();
    }
    if (target.size() > bounds.max_header_fields)
    {
        throw std::invalid_argument("HTTP/2 outbound header limit");
    }
    bool dated = false;
    for (const auto& item : source)
    {
        auto name = item.name;
        normalize_outbound_field(name, item.value, kind);
        // The caller sends these itself; a response's Content-Type field replaces response::content_type there.
        if (!trailers && (name == "content-length" || name == "host" || name == "content-type"))
        {
            continue;
        }
        // A response carries one Date: the handler's first.
        if (kind == field_kind::response && name == "date" && std::exchange(dated, true))
        {
            continue;
        }
        if (bounds.max_header_bytes - total < 32)
        {
            throw std::invalid_argument("HTTP/2 outbound header limit");
        }
        total += 32;
        if (name.size() > bounds.max_header_bytes - total
            || item.value.size() > bounds.max_header_bytes - total - name.size()
            || target.size() >= bounds.max_header_fields)
        {
            throw std::invalid_argument("HTTP/2 outbound header limit");
        }
        total += name.size() + item.value.size();
        target.push_back({std::move(name), item.value, item.never_index});
    }
}

void check_combined_headers(const fields& headers, const fields& trailers, const limits& bounds)
{
    // Charge the fixed 32 bytes per field once (RFC 9113). Check the
    // count by subtraction so the sum and product below cannot overflow.
    const auto limit = std::min(bounds.max_header_fields, bounds.max_header_bytes / 32);
    if (headers.size() > limit || trailers.size() > limit - headers.size())
    {
        throw std::invalid_argument("HTTP/2 combined header/trailer limit");
    }
    auto remaining = bounds.max_header_bytes - (headers.size() + trailers.size()) * 32;
    for (const auto* group : {&headers, &trailers})
    {
        for (const auto& field : *group)
        {
            if (field.name.size() > remaining || field.value.size() > remaining - field.name.size())
            {
                throw std::invalid_argument("HTTP/2 combined header/trailer limit");
            }
            remaining -= field.name.size() + field.value.size();
        }
    }
}

// A buffered response or a completed body writer already owns its trailers.
// Every field is retained, so normalize in place and transfer the entire map.
void take_trailers(fields& target, fields& source, const limits& bounds, const fields& headers = {})
{
    if (!target.empty())
    {
        add_headers(target, source, bounds, field_kind::trailer);
        source.clear();
        check_combined_headers(headers, target, bounds);
        return;
    }
    check_combined_headers(headers, source, bounds);
    for (auto& field : source)
    {
        normalize_outbound_field(field.name, field.value, field_kind::trailer);
    }
    target = std::move(source);
    source = {};
}

struct request_fields
{
    fields headers, trailers;
};

// Compare all application fields in wire order, including duplicates.
// Only immutable fields can be shared. Each connection keeps its own HPACK
// encoding and checks the table revision before reusing it.
struct response_head
{
    unsigned status = 0;
    std::uint8_t extra = 0;
    bool generated_date = false;
    bool typed = false;
    std::time_t second = 0;
    std::uint64_t hint = 0;
    std::optional<std::uint64_t> length;
    fields headers;
    // Original names only. Their boundaries come from the corresponding
    // lowercase fields in headers. A spelling change is an ordinary miss.
    std::string names;

    bool matches(
        unsigned code,
        std::optional<std::uint64_t> bytes,
        std::string_view type,
        std::time_t now,
        const fields& supplied
    ) const
    {
        if (status != code || length != bytes || extra != supplied.size() || (generated_date && second != now))
        {
            return false;
        }
        const auto start = headers.size() - extra;
        if (typed ? headers[start - 1].value != type : !type.empty())
        {
            return false;
        }
        if (!extra)
        {
            return true;
        }
        auto spelling = std::string_view(names);
        const auto* expected = headers.begin() + start;
        for (const auto& field : supplied)
        {
            const auto size = expected->name.size();
            if (field.never_index || field.value != expected->value || field.name != spelling.substr(0, size))
            {
                return false;
            }
            spelling.remove_prefix(size);
            ++expected;
        }
        return true;
    }

    // Called only on a head with a managed Content-Length. In independent
    // mode regenerate the digits even when the numeric value is unchanged.
    bool write_length(std::uint64_t value, const limits& bounds)
    {
        auto& field = headers[1].value;
        if (value < 10)
        {
            field.assign(1, static_cast<char>('0' + value));
            return true;
        }
        std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 1> digits{};
        const auto* end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
        const auto size = static_cast<std::size_t>(end - digits.data());
        if (size > field.size())
        {
            // Only a wider decimal field can exceed the previously checked
            // limit. Leave the old head intact on a miss.
            auto total = size - field.size();
            for (const auto& item : headers)
            {
                total += 32 + item.name.size() + item.value.size();
            }
            if (total > bounds.max_header_bytes)
            {
                return false;
            }
        }
        field.assign(digits.data(), size);
        return true;
    }

    static std::optional<std::size_t> reusable_name_bytes(
        const fields& built,
        std::size_t managed,
        std::size_t supplied
    )
    {
        // Exclude discarded or overridden fields. Retain neither explicit
        // never-indexed values nor any field that HPACK treats as sensitive.
        if (built.size() != managed + supplied)
        {
            return std::nullopt;
        }
        std::size_t bytes = 0;
        for (std::size_t i = managed; i < built.size(); ++i)
        {
            const auto& field = built[i];
            if (field.never_index || field.name.size() > 64 || field.value.size() > 128 || hpack::sensitive(field.name))
            {
                return std::nullopt;
            }
            bytes += field.name.size();
        }
        return bytes;
    }
};

struct shared_head
{
    using owner = std::shared_ptr<const response_head>;
    owner head;
    hpack_encoding encoding;

    // Consult the worker only on a connection-local miss. Changing a head
    // never invalidates another connection's fields or HPACK indices.
    static owner& candidate(std::uint64_t hint)
    {
        static thread_local http::detail::shared_head_cache<owner> heads;
        return heads.candidate(hint, [hint](const auto& entry) { return !entry || entry->hint == hint; });
    }
};

// The stream table owns stable list nodes, including across index rebuilds.
// Queue them in request completion order, which can differ from stream ID
// order. Unlink before starting a handler or processing a peer reset.
class ready_streams
{
public:
    bool empty() const noexcept
    {
        return !first_;
    }

    void push_back(int32_t id, wire::stream& item) noexcept
    {
        item.ready_id = id;
        item.ready_prev = last_;
        (last_ ? last_->ready_next : first_) = &item;
        last_ = &item;
    }

    bool erase(wire::stream& item) noexcept
    {
        if (!item.ready_id)
        {
            return false;
        }
        auto* prev = item.ready_prev;
        auto* next = item.ready_next;
        (prev ? prev->ready_next : first_) = next;
        (next ? next->ready_prev : last_) = prev;
        item.ready_id = 0;
        item.ready_prev = item.ready_next = nullptr;
        return true;
    }

    std::pair<int32_t, wire::stream&> pop_front() noexcept
    {
        auto& item = *first_;
        const auto id = item.ready_id;
        erase(item);
        return {id, item};
    }

private:
    wire::stream* first_ = nullptr;
    wire::stream* last_ = nullptr;
};

// The HTTP/2 engine's handler: the application side of one connection.
struct session
{
    // A successful buffered close only retires that stream. Another
    // request cannot change the DATA order within the same pump turn.
    static constexpr bool stable_buffered_close = true;
    limits bounds;
    bool server;
    http::http_dispatch* dispatch = nullptr;
    io_context::timer_handle first_head_timer;
    // Server timeouts (server_options).
    std::optional<std::chrono::milliseconds> idle_timeout, request_timeout, send_timeout;
    // Only exchanges still delivering input or finishing a handler after wire retirement live here.
    std::map<int32_t, stream_state> lingering;
    std::size_t application_streams = 0;

    wire::stream_table& streams()
    {
        return engine.open_streams();
    }

    ready_streams ready;
    response_head last_head;
    std::conditional_t<http::detail::cache_request_fields, hpack_encoding, hpack_indices> last_encoding;
    http::detail::shared_head_cache<shared_head> shared_heads;

    std::vector<http::response> responses;
    std::exception_ptr refused;
    std::size_t accepted = 0, completed = 0, buffered = 0;
    bool goaway = false, peer_settings = false, settings_acknowledged = false;
    bool new_upload = false;
    std::uint32_t peer_error = wire::no_error, local_error = wire::no_error;
    // Declared last: the engine and its streams are destroyed before the rest of the session.
    wire::engine<session> engine;

    static limits checked(limits bounds)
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
        return bounds;
    }

    explicit session(bool is_server, limits value)
        : bounds(checked(value))
        , server(is_server)
        , engine(is_server, bounds, *this)
    {
        const wire::setting settings[] = {
            {wire::settings_max_concurrent_streams, static_cast<uint32_t>(bounds.max_concurrent_streams)},
            {wire::settings_max_header_list_size,
             static_cast<uint32_t>(std::min<std::size_t>(bounds.max_header_bytes, UINT32_MAX))},
            {server ? wire::settings_enable_connect_protocol : wire::settings_enable_push, server ? 1U : 0U},
            {wire::settings_header_table_size, static_cast<std::uint32_t>(bounds.max_dynamic_table_bytes)},
            {wire::settings_no_rfc7540_priorities, 1},
            {wire::settings_initial_window_size, bounds.initial_stream_receive_window}
        };
        engine.submit_settings(settings);
        engine.set_connection_receive_window(bounds.connection_receive_window);
    }

    ~session() = default;
    session(const session&) = delete;
    session& operator=(const session&) = delete;

    std::uint32_t protocol_failure() const
    {
        const auto engine_error = engine.connection_error();
        return engine_error != wire::no_error ? engine_error : local_error != wire::no_error ? local_error : peer_error;
    }

    void abort(std::uint32_t code)
    {
        local_error = code;
        engine.terminate(code);
    }

    // An exception from a handler event, which failed the connection.
    void rethrow() const
    {
        if (const auto failure = engine.handler_failure())
        {
            std::rethrow_exception(failure);
        }
    }

    void on_headers_begin(int32_t id, wire::stream& state, wire::block_kind kind, bool end_stream)
    {
        if (server && kind == wire::block_kind::request)
        {
            // A request completed by HEADERS cannot time out waiting for DATA.
            // Count even a refused stream until its reset retires it.
            state.counted = true;
            if (!end_stream && request_timeout && !state.connect_request)
            {
                state.opened = engine.received_at();
                new_upload = true;
            }
            const auto open = ++application_streams;
            if (accepted >= bounds.max_requests_per_connection || open > bounds.max_concurrent_streams)
            {
                reset(id, state, wire::refused_stream);
                return;
            }
            ++accepted;
            state.request().version = "HTTP/2";
        }
        state.trailer_block = kind == wire::block_kind::headers && (server || state.final_status);
        if (!server && !state.trailer_block)
        {
            auto& response = state.response();
            response.headers.clear();
            response.status = 0;
            response.version = "HTTP/2";
            response.content_type.clear();
        }
    }

    void store_header(int32_t id, stream_state& state, auto& field)
    {
        auto& key = field.name;
        auto& text = field.value;
        if (state.trailer_block)
        {
            if (key.starts_with(':') || key == "content-length" || key == "host" || key == "te")
            {
                reset(id, state, wire::protocol_error);
                return;
            }
            (state.flow ? state.flow->trailers
             : server   ? state.request().trailers
                        : state.response().trailers)
                .push_back({std::string(std::move(key)), std::string(std::move(text)), field.never_index});
        }
        else if (!key.starts_with(':'))
        {
            if (!server && key == "content-type")
            {
                // A received response carries Content-Type only in response::content_type.
                state.response().content_type = std::move(text);
                return;
            }
            (server ? state.request().headers : state.response().headers)
                .push_back({std::string(std::move(key)), std::string(std::move(text)), field.never_index});
        }
        else if (key == ":method" && server)
        {
            state.request().method = std::move(text);
        }
        else if (key == ":protocol" && server)
        {
            state.request().connect_protocol = std::move(text);
        }
        else if (key == ":path" && server)
        {
            state.request().target = std::move(text);
        }
        else if (key == ":authority" && server)
        {
            state.request().headers.push_back({"host", std::string(std::move(text)), field.never_index});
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
                throw http::protocol_error("invalid HTTP/2 response status");
            }
            state.response().status = status;
            state.final_status = status >= 200;
            if (!state.final_status && state.client().informational++ == bounds.max_informational_responses)
            {
                reset(id, state, wire::protocol_error);
            }
        }
    }

    // validate_fields has already checked the complete pseudo-header set. Outside
    // CONNECT, :method, :path, :scheme and :authority have distinct initials.
    // Write straight into the request: no view of the decoder escapes this call.
    static void copy_request_views(http::request& request, std::uint16_t& port, std::span<const indexed_field> fields)
    {
        static_assert(!indexed_field::never_index); // Never-indexed literals take the full decoding path.
        auto* next = request.headers.begin();
        const auto append = [&](std::string_view name, std::string_view value)
        {
            if constexpr (http::detail::cache_request_fields)
            {
                next->name = name;
                next->value = value;
            }
            else
            {
                // Fresh and independently recycled fields are empty. Appending
                // disjoint decoder views avoids the general replace path.
                next->name.append(name);
                next->value.append(value);
            }
            next->never_index = false;
            ++next;
        };
        for (const auto& field : fields)
        {
            const auto name = field.name;
            const auto value = field.value;
            if (!name.starts_with(':'))
            {
                append(name, value);
                continue;
            }
            switch (name[1])
            {
                case 'm':
                    request.method.append(value);
                    break;
                case 'p':
                    http::detail::idle_targets::assign(request.target, value);
                    break;
                case 's':
                    port = value == "https" ? 443 : value == "http" ? 80 : 0;
                    break;
                case 'a':
                    append("host", value);
                    break;
                default:
                    throw std::logic_error("unexpected validated HTTP/2 pseudo-header");
            }
        }
    }

    // Move owned fields into the same request slots. This keeps the
    // decoder's growth capacity out of long-lived requests. Pseudo-fields
    // form a prefix, with any :authority becoming the first Host.
    static void take_request_fields(wire::stream& state, http::header_map& fields)
    {
        auto& request = state.request();
        auto* next = request.headers.begin();
        auto* first = fields.begin();
        auto* const end = fields.end();
        while (first != end && first->name.starts_with(':'))
        {
            auto& field = *first++;
            switch (field.name[1])
            {
                case 'm':
                    request.method = std::move(field.value);
                    break;
                case 'p':
                    request.target = std::move(field.value);
                    break;
                case 's':
                    state.authority_default_port = field.value == "https" ? 443 : field.value == "http" ? 80 : 0;
                    break;
                case 'a':
                    field.name = "host";
                    *next++ = std::move(field);
                    break;
                default:
                    throw std::logic_error("unexpected validated HTTP/2 pseudo-header");
            }
        }
        std::move(first, end, next);
    }

    static void make_request_fields(http::request& request, std::size_t fields)
    {
        auto& headers = request.headers;
        // Exactly method, path and scheme have separate slots. Validation
        // requires at least one other field (:authority or a regular Host).
        // Set up contiguous destinations once, including the inline slot.
        if (fields == 4)
        {
            headers.push_back({});
        }
        else
        {
            http::detail::idle_headers::local().take(headers, fields - 3);
        }
    }

    // Decoded fields, or with HPACK's borrowed views a request's fields.
    template <class Fields>
    void on_fields(int32_t id, wire::stream& state, Fields& decoded, std::size_t list_size)
    {
        if (state.resetting)
        {
            return;
        }
        // Trailers arrive as one complete field section, including all
        // CONTINUATION frames. HPACK already charged every name and value.
        if (list_size > bounds.max_header_bytes - state.header_bytes
            || decoded.size() > bounds.max_header_fields - state.header_fields
            || (state.trailer_block
                && (list_size > bounds.max_trailer_bytes || decoded.size() > bounds.max_trailer_fields)))
        {
            reset(id, state, wire::protocol_error);
            return;
        }
        state.header_bytes += list_size;
        state.header_fields += decoded.size();
        if (server && !state.trailer_block && !state.connect_request)
        {
            make_request_fields(state.request(), decoded.size());
            if constexpr (std::same_as<Fields, std::span<indexed_field>>)
            {
                copy_request_views(state.request(), state.authority_default_port, decoded);
            }
            else
            {
                take_request_fields(state, decoded);
            }
            return;
        }
        for (auto& field : decoded)
        {
            store_header(id, state, field);
            if (state.resetting)
            {
                break;
            }
        }
    }

    void on_data(int32_t id, wire::stream& state, std::string_view bytes)
    {
        const auto size = bytes.size();
        if (auto* observation = state.delivery.get())
        {
            observation->received = state.received_bytes;
        }
        auto& body = server ? state.request().body : state.response().body;
        const bool too_large = state.flow ? !state.flow->accepts(size) : size > bounds.max_body_bytes - body.size();
        const bool buffer_full = server && !state.flow && size > bounds.max_buffered_body_bytes - buffered;
        if (state.resetting || too_large || buffer_full
            || (!server && !state.connect_request && state.response().status == 205 && size != 0))
        {
            engine.consume_connection(size);
            if (!state.resetting)
            {
                reset(
                    id,
                    state,
                    buffer_full && !too_large && !state.incoming_complete ? wire::refused_stream : wire::protocol_error
                );
            }
            return;
        }
        if (state.flow)
        {
            state.flow->append(reinterpret_cast<const uint8_t*>(bytes.data()), size);
            return;
        }
        body.append(bytes);
        if (server)
        {
            buffered += size;
            state.buffered += size;
        }
        engine.consume_connection(size);
        engine.consume_stream(id, state, size);
    }

    void on_settings(bool acknowledgment)
    {
        if (acknowledgment)
        {
            settings_acknowledged = true;
        }
        else
        {
            peer_settings = true;
        }
    }

    void on_goaway(uint32_t error)
    {
        goaway = true;
        peer_error = error;
    }

    void on_peer_reset(int32_t id)
    {
        const auto found = streams().find(id);
        if (found != streams().end() && found->second.flow && !found->second.resetting && found->second.flow->tunneled)
        {
            found->second.flow->failure = std::make_exception_ptr(
                std::system_error(std::make_error_code(std::errc::connection_reset), "HTTP/2 tunnel reset")
            );
        }
    }

    std::shared_ptr<http::stream_exchange> select_flow(const http::request& request)
    {
        auto flow = dispatch->select(request, bounds.max_streamed_body_bytes, bounds.max_body_bytes);
        if (flow && dispatch->connection && request.method != "CONNECT")
        {
            // Borrow only until the driver sends, seals or retains the frames.
            // CONNECT keeps its separate tunnel lifetime and smaller handoffs.
            flow->borrow_output = true;
        }
        return flow;
    }

    void on_headers_end(int32_t id, wire::stream& state, wire::block_kind kind, bool end_stream)
    {
        if (state.resetting)
        {
            return;
        }
        if (server && kind == wire::block_kind::request)
        {
            auto& request = state.request();
            request.connection = dispatch->connection;
            if (state.authority_default_port
                && state.authority_default_port != (dispatch->connection && dispatch->connection->secure ? 443 : 80))
            {
                auto info = std::make_shared<http::connection_info>(
                    dispatch->connection ? *dispatch->connection : http::connection_info{}
                );
                info->authority_default_port = state.authority_default_port;
                request.connection = std::move(info);
            }
            if (request.method == "CONNECT" && request.connect_protocol.empty())
            {
                // Classic CONNECT requires :authority. It precedes all
                // ordinary fields and is the only pseudo-field mapped
                // into the validated request's headers.
                if (request.headers.empty() || request.headers.front().name != "host"
                    || !http::http_url::valid_connect_authority(request.headers.front().value))
                {
                    reset(id, state, wire::protocol_error);
                    return;
                }
                request.target = request.headers.front().value;
                request.form = http::target_form::authority;
            }
            else if (request.target == "*")
            {
                request.form = http::target_form::asterisk;
            }
            first_head_timer.cancel();
            if (state.merge_cookies)
            {
                http::join_cookie_fields(request.headers);
            }
            state.flow = select_flow(request);
            if (state.flow || request.method == "CONNECT")
            {
                ready.push_back(id, state);
            }
        }
        if (!server)
        {
            auto& client = state.client();
            if (client.job && !state.trailer_block)
            {
                if (state.final_status)
                {
                    client.job->finish_informational();
                }
                else if (!client.job->report_informational(client.response))
                {
                    reset(id, state, wire::enhance_your_calm);
                    return;
                }
            }
            if (state.flow && state.final_status && !state.trailer_block)
            {
                if (state.connect_request && client.response.status < 300)
                {
                    state.flow->accept_tunnel();
                }
                // A client's streaming flow gets its response channel when it is created.
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
                if (state.flow->response_head->try_send(client.response) != send_status::sent)
                {
                    reset(id, state, wire::enhance_your_calm);
                }
            }
        }
        if (end_stream)
        {
            end_input(id, state);
        }
    }

    void on_end_stream(int32_t id, wire::stream& state)
    {
        if (!state.resetting)
        {
            end_input(id, state);
        }
    }

    void end_input(int32_t id, wire::stream& state)
    {
        state.incoming_complete = true;
        if (state.flow)
        {
            state.flow->end_input();
        }
        else if (server && !state.connect_request)
        {
            ready.push_back(id, state);
        }
    }

    void recycle_request(http::request& request) noexcept
    {
        if (dispatch)
        {
            http::detail::idle_targets::release(request.target, dispatch->io.profile());
            if (request.headers.size() > 1)
            {
                http::detail::idle_headers::local().put(request.headers, dispatch->io.profile());
            }
        }
    }

    void submit_complete(wire::stream& state) noexcept
    {
        state.replied = true;
        // The complete buffered request has no readers after the handler
        // returns. Reuse its fields and target while DATA waits for credit.
        // A response trailer can still use the separate request trailer slot.
        if (!state.flow && state.incoming_complete)
        {
            recycle_request(state.request());
            // A full pool, large target or never-indexed field can keep storage out of the cache.
            auto& request = state.request();
            if (!request.headers.empty())
            {
                request.headers.clear();
            }
            if (request.target.capacity() > std::string{}.capacity())
            {
                std::string{}.swap(request.target);
            }
            if (!state.reply_trailers && !request.trailers.empty())
            {
                request.trailers.clear();
            }
        }
    }

    // Normal server close without a live body stream. No callback here
    // may reenter the stream table during a batched release.
    void retire_buffered(wire::stream& state) noexcept
    {
        if (state.counted)
        {
            ready.erase(state);
            buffered -= std::exchange(state.buffered, 0);
            if (!state.replied)
            {
                recycle_request(state.request());
            }
            --application_streams;
        }
    }

    void on_close(int32_t id, wire::stream& state, uint32_t error)
    {
        if (server && !state.flow && error == wire::no_error)
        {
            retire_buffered(state);
            return;
        }
        if (server && !state.counted)
        {
            return; // The initial field section never reached the application.
        }
        const bool waiting = ready.erase(state);
        const auto tunnel_failure = state.flow ? state.flow->failure : std::exception_ptr{};
        if (!server)
        {
            auto& client = state.client();
            if (tunnel_failure || error != wire::no_error || !state.incoming_complete || !state.final_status)
            {
                const bool refusal = error == wire::refused_stream && !state.final_status;
                auto failure =
                    refusal
                        ? std::make_exception_ptr(http::request_refused("HTTP/2 request refused"))
                        : std::make_exception_ptr(http::stream_failure("HTTP/2 stream reset or incomplete response"));
                if (client.job)
                {
                    if (!client.job->done)
                    {
                        if (refusal && !goaway && !state.flow)
                        {
                            client.job->outgoing.body = std::move(state.outgoing);
                            client.job->refuse(failure);
                        }
                        else
                        {
                            client.job->fail(tunnel_failure ? tunnel_failure : failure);
                        }
                    }
                }
                else if (error == wire::refused_stream && goaway)
                {
                    refused = std::move(failure);
                }
                else
                {
                    std::rethrow_exception(failure);
                }
            }
            else if (client.job)
            {
                client.job->complete(std::move(client.response));
            }
            else
            {
                responses.at(client.result_index) = std::move(client.response);
            }
            ++completed;
        }
        if (dispatch && error != wire::no_error)
        {
            dispatch->cancel(id);
        }
        buffered -= std::exchange(state.buffered, 0);
        if (state.flow)
        {
            if (!server || waiting || tunnel_failure || error != wire::no_error)
            {
                state.flow->close();
            }
            // A peer can send RST_STREAM(NO_ERROR) before dispatch. No
            // handler will ever finish such an exchange or return its credit.
            if (!waiting && error == wire::no_error && !tunnel_failure && !state.resetting
                && (server ? !state.flow->finished : !state.flow->input.empty()))
            {
                // Wire completion and delivery to the coroutine are distinct events.
                lingering.emplace(id, std::move(static_cast<stream_state&>(state)));
                return;
            }
            discard_input(state);
        }
        else if (server && !state.replied)
        {
            recycle_request(state.request());
        }
        --application_streams;
    }

    void discard_input(stream_state& stream)
    {
        auto& flow = *stream.flow;
        engine.consume_connection(std::exchange(flow.credit, 0) + flow.input.size());
        flow.input.clear();
    }

    // Lingering exchanges only return connection credit. An open stream
    // has its own receive window as well.
    std::size_t return_credit(stream_state& stream)
    {
        const auto credit = std::exchange(stream.flow->credit, 0);
        if (credit)
        {
            engine.consume_connection(credit);
        }
        return credit;
    }

    void return_credit(int32_t id, wire::stream& stream)
    {
        if (const auto credit = return_credit(stream))
        {
            engine.consume_stream(id, stream, credit);
        }
    }

    void stop_datagram_tunnels()
    {
        for (auto& [id, stream] : streams())
        {
            if (stream.flow && stream.flow->datagram_protocol && !stream.resetting)
            {
                reset(id, stream, wire::cancel);
            }
        }
    }

    void reset(int32_t id, stream_state& stream, uint32_t code)
    {
        engine.submit_reset(id, code);
        stream.resetting = true;
        if (dispatch)
        {
            dispatch->cancel(id);
        }
        buffered -= std::exchange(stream.buffered, 0);
        std::string{}.swap(server ? stream.request().body : stream.response().body);
        if (stream.flow)
        {
            stream.flow->close();
            discard_input(stream);
        }
    }

    void finish_stream_data(int32_t id, wire::stream& stream)
    {
        auto& fields = stream.flow->outgoing_trailers;
        if (!fields.empty())
        {
            try
            {
                auto& extra = stream.extension();
                take_trailers(extra.trailers, fields, extra.trailer_limits(bounds));
            }
            catch (const std::logic_error&)
            {
                reset(id, stream, wire::protocol_error);
                return;
            }
        }
        stream.mark_data_finished();
    }

    bool blocked_output() const
    {
        return engine.output_blocked();
    }

    static bool has_response_data(const wire::stream& stream)
    {
        return !stream.resetting && (!stream.buffered_body.empty() || (stream.flow && !stream.flow->output.empty()));
    }

    // The stream has response data to send and its own flow-control window is closed. A stream that waits for the
    // connection window is not stalled by itself: the streams of a connection share that window in turns.
    static bool awaits_credit(const wire::stream& stream)
    {
        return has_response_data(stream) && stream.send_window <= 0;
    }

    // Response data waits for the connection's flow-control window.
    bool awaits_connection_credit() const
    {
        return engine.connection_send_window() <= 0 && engine.credit_starved();
    }

    wire::body_chunk provide(int32_t, wire::stream& state, std::size_t capacity)
    {
        if (state.flow && state.flow->started)
        {
            auto& flow = *state.flow;
            if (flow.output.empty())
            {
                if (!flow.write_finished)
                {
                    flow.deferred = true;
                    return {.status = wire::body_status::deferred};
                }
                return {.status = end_body(state)};
            }
            // release_output schedules the writer on this owner. The slice
            // remains valid through framing, before the pump can yield.
            const auto bytes = flow.output.substr(flow.offset, capacity);
            flow.offset += bytes.size();
            if (flow.offset == flow.output.size())
            {
                flow.release_output();
                if (flow.borrow_output)
                {
                    if (!flow.write_finished)
                    {
                        // The producer cannot publish its next slice until the pump yields.
                        // Park now, without choosing the same empty stream again.
                        flow.deferred = true;
                        return {.bytes = bytes, .status = wire::body_status::pause, .borrow_through_write = true};
                    }
                    // The gateway supplied the complete body. End on the last
                    // credited DATA fragment, including across a window stall.
                    return {.bytes = bytes, .status = end_body(state), .borrow_through_write = true};
                }
            }
            return {.bytes = bytes, .borrow_through_write = flow.borrow_output};
        }
        if (server)
        {
            // Buffered responses use body.buffered. Only trailers can remain.
            return {.status = end_body(state)};
        }
        // A buffered client upload can retire in finish_data. Frame its
        // bytes immediately and never lend them to a pending write.
        auto& offset = state.client().upload_offset;
        const auto bytes = std::string_view(state.outgoing).substr(offset, capacity);
        offset += bytes.size();
        return {.bytes = bytes, .status = offset == state.outgoing.size() ? end_body(state) : wire::body_status::more};
    }

    // The body has ended: the stream ends with it or with the trailers.
    static wire::body_status end_body(wire::stream& state)
    {
        return state.has_trailers() ? wire::body_status::trailers : wire::body_status::end;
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
        if (!http::multiplex_fields::valid_token(request.method)
            || (connect
                && (!flow || flow->declared
                    || (extended && !http::multiplex_fields::valid_token(request.connect_protocol))))
            || (!connect && !request.connect_protocol.empty())
            || (classic && !http::http_url::valid_connect_authority(authority))
            || (!classic
                && (request.target.empty() || (request.target.front() != '/' && request.target != "*")
                    || (request.target == "*" && request.method != "OPTIONS")))
            || !valid_value(request.target) || request.target.find_first_of(" \t") != std::string::npos)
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
        const bool has_body = streaming || !request.body.empty() || !fields.trailers.empty();
        auto [id, state] = engine.submit_request(std::move(fields.headers), {.provided = has_body});
        ++application_streams;
        auto& client = state.client();
        client.job = job;
        if (streaming)
        {
            state.flow = job->flow;
        }
        client.result_index = index;
        state.outgoing = std::move(request.body);
        if (!fields.trailers.empty())
        {
            state.extension().trailers = std::move(fields.trailers);
        }
        if (streaming)
        {
            state.extension().charge(client.pending_head);
        }
        if (streaming && state.flow->write_finished && state.flow->output.empty())
        {
            finish_stream_data(id, state);
        }
        else if (!streaming && state.outgoing.empty())
        {
            state.mark_data_finished();
        }
    }

    void inform(int32_t id, const http::response& result)
    {
        fields headers{{":status", std::to_string(result.status)}};
        add_headers(headers, result.headers, bounds, field_kind::response);
        check_combined_headers(headers, {}, bounds);
        engine.submit_informational(id, headers);
    }

    // A buffered reply with no application fields or trailers needs only
    // the managed fields. The cached head has already passed field validation.
    bool prepare_buffered(http::response& result)
    {
        if (last_head.status != result.status || !last_head.length || last_head.extra || !last_head.generated_date
            || last_head.second != std::time(nullptr)
            || (last_head.typed ? last_head.headers.back().value != result.content_type : !result.content_type.empty()))
        {
            return false;
        }
        const auto length = result.body.size();
        const bool changed = *last_head.length != length;
        if ((!http::detail::cache_request_fields || changed) && !last_head.write_length(length, bounds))
        {
            return false;
        }
        if (changed)
        {
            last_head.length = length;
            last_encoding = {};
            last_encoding.generated_date = last_head.generated_date;
        }
        return true;
    }

    bool reuse_buffered(int32_t id, wire::stream& state, http::response& result)
    {
        if (!prepare_buffered(result))
        {
            return false;
        }
        state.outgoing = std::move(result.body);
        if (auto* observation = state.delivery.get())
        {
            observation->outcome.status = result.status;
        }
        engine.submit_response(
            id,
            state,
            last_head.headers,
            {.buffered = state.outgoing, .provided = true},
            &last_encoding
        );
        submit_complete(state);
        return true;
    }

    void respond(int32_t id, wire::stream& state, http::response& result, bool streaming = false)
    {
        if (result.status < 200 || result.status > 599 || (result.status == 204 && !valid_value(result.content_type)))
        {
            throw std::invalid_argument("invalid HTTP/2 response");
        }
        const bool tunnel = state.connect_request && result.status < 300;
        const bool no_body =
            !tunnel && (state.head_request || result.status == 204 || result.status == 205 || result.status == 304);
        if (!result.body.empty() && !streaming && !no_body && !tunnel && result.headers.empty()
            && result.trailers.empty() && !state.has_trailers() && !state.split_body
            && reuse_buffered(id, state, result))
        {
            return;
        }
        std::optional<std::uint64_t> length =
            streaming ? state.flow->declared : std::optional(result.body_view().size());
        if ((state.head_request || result.status == 304) && result.representation_length && result.status != 204
            && result.status != 205)
        {
            length = result.representation_length;
        }
        else if (result.status == 204 || result.status == 304 || tunnel)
        {
            length.reset();
        }
        else if (result.status == 205)
        {
            length = 0;
        }
        // Reusable heads contain every supplied field, in order, with no
        // overrides. An exact match already checks for a handler's Date or
        // Content-Type, so only scan separately when constructing a new head.
        std::string_view type = result.status == 204 ? std::string_view{} : result.content_type;
        const bool shared = !streaming && !no_body && result.body.empty() && result.shared_body;
        bool cacheable = type.size() <= 128 && !tunnel && result.headers.size() <= (shared ? 8 : 4);
        // Independent mode only keeps encoded blocks for shared file metadata.
        // Other user fields take the general encoder on every request.
        bool share = shared;
        if constexpr (!http::detail::cache_request_fields)
        {
            share = shared && !result.headers.empty();
            cacheable = cacheable && (share || result.headers.empty());
        }
        auto hint = length.value_or(0);
        const auto compatible = [&hint](const shared_head& prior) { return !prior.head || prior.head->hint == hint; };
        auto* slot = cacheable && share && length ? &shared_heads.candidate(hint, compatible) : nullptr;
        const auto now = cacheable ? std::time(nullptr) : std::time_t{};
        const auto matches = [&](const response_head* head)
        { return head && head->matches(result.status, length, type, now, result.headers); };
        const auto* cached = slot ? slot->head.get() : &last_head;
        bool hit = cacheable && matches(cached);
        // Keep the usual single lookup for distinct sizes. Two files of equal
        // length can alternate on one connection. Probe a second slot only
        // on a conflicting validator, then compare the entire current head.
        if (!hit && slot && cached && cached->length == length)
        {
            const auto* tag = result.headers.find("etag");
            if (tag != result.headers.end() && !tag->never_index && !tag->value.empty() && tag->value.size() <= 128
                && tag->value != cached->headers.get("etag"))
            {
                hint ^= std::hash<std::string_view>{}(tag->value);
                slot = &shared_heads.candidate(hint, compatible);
                cached = slot->head.get();
                hit = matches(cached);
            }
        }
        shared_head::owner* metadata = nullptr;
        if (!hit && slot && length && !http::detail::file_metadata_only(result.headers))
        {
            cacheable = http::detail::cache_request_fields;
        }
        else if (!hit && slot && length)
        {
            metadata = &shared_head::candidate(hint);
            if (matches(metadata->get()))
            {
                // The producing connection may allow larger field sections.
                check_combined_headers((*metadata)->headers, {}, bounds);
                slot->head = *metadata;
                cached = slot->head.get();
                slot->encoding = {};
                slot->encoding.generated_date = cached->generated_date;
                hit = true;
            }
        }
        std::optional<fields> temporary;
        if (!hit)
        {
            // A tunnel is not a message of this server; a handler's own Date is sent as it is.
            bool dated = tunnel;
            bool type_overridden = false;
            for (const auto& field : result.headers)
            {
                if (field.name.size() == 4 && ascii::iequals(field.name, "date"))
                {
                    dated = true;
                }
                else if (field.name.size() == 12 && ascii::iequals(field.name, "content-type") && !type_overridden)
                {
                    // A Content-Type among the header fields replaces response::content_type; only the first is sent.
                    type = field.value;
                    type_overridden = true;
                }
            }
            if (result.status == 204)
            {
                type = {};
            }
            const auto date =
                dated ? std::string_view{} : http::date_field::value(cacheable ? now : std::time(nullptr));
            auto& headers = temporary.emplace();
            headers.reserve(4 + result.headers.size());
            headers.push_back({":status", std::to_string(result.status)});
            if (length)
            {
                headers.push_back({"content-length", std::to_string(*length)});
            }
            if (!date.empty())
            {
                headers.push_back({"date", std::string(date)});
            }
            const bool typed = !type.empty();
            if (typed)
            {
                headers.push_back(
                    {"content-type", type_overridden ? std::string(type) : std::move(result.content_type)}
                );
            }
            const auto managed = headers.size();
            add_headers(headers, result.headers, bounds, field_kind::response);
            const auto name_bytes =
                cacheable ? response_head::reusable_name_bytes(headers, managed, result.headers.size()) : std::nullopt;
            cacheable = name_bytes.has_value();
            if (cacheable)
            {
                auto fresh = slot ? std::make_shared<response_head>() : nullptr;
                auto& next = fresh ? *fresh : last_head;
                next.names.reserve(*name_bytes);
                next.names.clear();
                for (const auto& field : result.headers)
                {
                    next.names.append(field.name);
                }
                next.generated_date = !date.empty();
                next.second = now;
                next.typed = typed;
                next.status = result.status;
                next.extra = static_cast<std::uint8_t>(result.headers.size());
                next.length = length;
                next.headers = std::move(headers);
                temporary.reset();
                if (slot)
                {
                    next.hint = hint;
                    slot->head = std::move(fresh);
                    cached = slot->head.get();
                    if (metadata)
                    {
                        *metadata = slot->head;
                    }
                    slot->encoding = {};
                    slot->encoding.generated_date = !date.empty();
                }
                else
                {
                    last_encoding = {};
                    last_encoding.generated_date = !date.empty();
                }
            }
        }
        else if (!http::detail::cache_request_fields && !slot && length)
        {
            // The match above checks the current representation length against
            // the HPACK hint. Regenerate its field in our reusable storage.
            last_head.write_length(*length, bounds);
        }
        const auto& headers = temporary ? *temporary : cached->headers;
        if (!no_body)
        {
            if (result.body.empty() && result.shared_body)
            {
                state.split_body = std::move(result.shared_body);
            }
            else
            {
                state.outgoing = std::move(result.body);
            }
        }
        if (!no_body && !result.trailers.empty())
        {
            if (!streaming && !state.flow && state.incoming_complete)
            {
                // Both the request and its handler are finished. Do not
                // keep two trailer containers alive during a blocked write.
                auto& retired = state.request().trailers;
                retired.clear();
                take_trailers(retired, result.trailers, bounds, headers);
                state.reply_trailers = true;
            }
            else
            {
                take_trailers(state.extension().trailers, result.trailers, bounds, headers);
            }
        }
        else if (state.has_trailers())
        {
            check_combined_headers(headers, state.outgoing_trailers(), bounds);
        }
        if (streaming)
        {
            state.extension().charge(headers);
        }
        // A handler may have completed an empty response before we serialize its head. Keep
        // END_STREAM on HEADERS (not an empty DATA frame), notably for gRPC Trailers-Only.
        const bool headers_only = streaming && !tunnel && state.flow->write_finished && state.flow->output.empty()
                                  && state.flow->outgoing_trailers.empty();
        const auto& payload = state.split_body ? *state.split_body : state.outgoing;
        wire::body_source body{
            .provided = !no_body && !headers_only && (streaming || !payload.empty() || state.has_trailers())
        };
        if (!streaming && !payload.empty())
        {
            body.buffered = payload;
        }
        if (auto* observation = state.delivery.get())
        {
            observation->outcome.status = result.status;
            if (tunnel)
            {
                observation->tunnel = true;
            }
        }
        if (slot)
        {
            engine.submit_response(id, state, headers, body, cacheable ? &slot->encoding : nullptr);
        }
        else
        {
            engine.submit_response(id, state, headers, body, cacheable ? &last_encoding : nullptr);
        }
        if (!streaming && payload.empty())
        {
            state.mark_data_finished();
        }
        submit_complete(state);
    }

    bool can_gather_small_replies()
    {
        // A complete small upstream reply uses one prefix and one body in the TCP writer.
        if (!dispatch->active || dispatch->completed.empty()
            || dispatch->completed.size() >= tcp_driver::max_buffers / 2 || !dispatch->stream_activity || !ready.empty()
            || bounds.max_queued_output_bytes < wire::write_budget || engine.connection_send_window() <= 0
            || engine.credit_starved() || !socket_completion_access::can_defer(dispatch->io))
        {
            return false;
        }
        return std::ranges::all_of(
            dispatch->completed,
            [this](const auto& result)
            {
                const auto it = streams().find(static_cast<std::int32_t>(result.id));
                if (result.error || it == streams().end() || it->second.resetting || it->second.replied
                    || it->second.send_window <= 0 || !it->second.incoming_complete)
                {
                    return false;
                }
                // finish_small_response owns the whole body before the first HEADERS.
                const auto& flow = it->second.flow;
                return flow && flow->head && flow->finished && !flow->output_storage.empty()
                       && flow->informational.empty();
            }
        );
    }

    void finish_handlers()
    {
        for (auto& result : dispatch->completed)
        {
            const auto id = static_cast<int32_t>(result.id);
            buffered -= result.buffered_body;
            if (const auto closed = lingering.find(id); closed != lingering.end())
            {
                discard_input(closed->second);
                lingering.erase(closed);
                --application_streams;
                continue;
            }
            auto found = streams().find(id);
            if (found == streams().end() || found->second.resetting)
            {
                continue;
            }
            auto& stream = found->second;
            if (result.malformed_capsule)
            {
                reset(id, stream, wire::protocol_error);
            }
            else if (
                result.cancelled
                || (!result.error && stream.flow && stream.flow->datagram_protocol && !stream.incoming_complete)
            )
            {
                // HTTP/2 has no way to stop only the request direction.
                reset(id, stream, wire::cancel);
            }
            else if (result.tunnel_transport_failure)
            {
                reset(id, stream, wire::connect_error);
            }
            else if (result.error && stream.replied)
            {
                reset(id, stream, result.cancelled ? wire::cancel : wire::internal_error);
            }
            else if (!stream.flow || result.error)
            {
                if (stream.flow)
                {
                    stream.flow->discard_response();
                }
                respond(id, stream, result.response);
            }
        }
        dispatch->completed.clear();
    }

    // Keep complete, bodyless requests off the stream table only while
    // they can finish in one turn. These rows own their fields just like
    // ordinary streams. No receive buffer or decoder view escapes parsing.
    struct short_row
    {
        explicit short_row(int32_t stream_id)
            : id(stream_id)
        {
        }

        int32_t id;
        std::uint16_t port = 0;
        bool site = false;
        std::size_t fields = 0;
        std::size_t list_size = 0;
        http::request request;
        std::shared_ptr<http::stream_exchange> flow;
        std::string body;

        // Reuse storage only after a read-only call on an exact static
        // route. Keep no parsed values, connection or snapshot between turns.
        bool release_fields() noexcept
        {
            if (flow || request.connection || request.route_snapshot || request.observation || request.matched_path)
            {
                return false;
            }
            // At most 128 rows per worker, each bounded like a single idle header slot.
            constexpr auto budget = http::detail::idle_headers::capacity_bytes / http::detail::idle_headers::slots;
            auto left = budget;
            if (const auto* fields = http::detail::header_storage::descriptors(request.headers))
            {
                if (fields->capacity() > left / sizeof(http::header_field))
                {
                    return false;
                }
                left -= fields->capacity() * sizeof(http::header_field);
            }
            const auto release = [&](std::string& value)
            {
                if (value.capacity() > left)
                {
                    return false;
                }
                left -= value.capacity();
                value.clear();
                return true;
            };
            for (auto& field : request.headers)
            {
                if (field.never_index || !release(field.name))
                {
                    return false;
                }
                if (!release(field.value)) [[unlikely]]
                {
                    // One large indexed value need not evict the entire batch.
                    // Charge the empty string's capacity against the same limit.
                    std::string{}.swap(field.value);
                    if (!release(field.value))
                    {
                        return false;
                    }
                }
            }
            request.form = http::target_form::origin;
            return release(request.method) && release(request.target) && release(body);
        }
    };

    struct short_queue : pace::detail::idle_cache
    {
        using idle_cache::watch;
        std::vector<short_row> storage;
        std::string framed;
        bool busy = false;
        bool recent = false;

        short_queue()
            : idle_cache(trim)
        {
        }

        static bool trim(idle_cache& entry) noexcept
        {
            auto& self = static_cast<short_queue&>(entry);
            if (self.busy || std::exchange(self.recent, false))
            {
                return true;
            }
            std::vector<short_row>{}.swap(self.storage);
            std::string{}.swap(self.framed);
            return false;
        }

        // A synchronous handler may drive another session on this worker.
        struct lease
        {
            short_queue& held;
            std::span<short_row> rows;
            bool keep = false;

            short_row& next(int32_t id)
            {
                const auto used = rows.size();
                if (used == held.storage.size())
                {
                    held.storage.emplace_back(id);
                    held.storage.back().request.version = "HTTP/2";
                }
                rows = std::span(held.storage).first(used + 1);
                rows.back().id = id;
                return rows.back();
            }

            explicit lease(short_queue& queue) noexcept
                : held(queue)
            {
                held.watch();
                held.busy = true;
            }

            lease(const lease&) = delete;
            lease& operator=(const lease&) = delete;
            lease(lease&&) = delete;
            lease& operator=(lease&&) = delete;

            ~lease()
            {
                if (keep)
                {
                    for (auto& row : rows)
                    {
                        if (!row.release_fields())
                        {
                            keep = false;
                            break;
                        }
                    }
                }
                if (!keep)
                {
                    held.storage.clear();
                }
                held.framed.clear();
                held.busy = false;
            }
        };
    };

    // Earlier replies already have their HEADERS queued. Reattach only
    // their DATA. The current handler may still be in flight, and the
    // remaining requests must be dispatched exactly once, in input order.
    wire::stream* expand_rows(std::span<short_row> rows, const short_row* current = nullptr)
    {
        wire::stream* active = nullptr;
        for (auto& row : rows)
        {
            auto& item = engine.expand_request(row.id);
            item.site_host = row.site;
            item.header_bytes = row.list_size;
            item.header_fields = row.fields;
            item.authority_default_port = row.port;
            if (!row.body.empty())
            {
                item.replied = true;
                item.outgoing = std::move(row.body);
                item.set_body({.buffered = item.outgoing, .provided = true});
            }
            else
            {
                // Later direct requests have not yet borrowed the batch's
                // connection. Give each promoted stream its own reference.
                if (!row.request.connection && &row != current)
                {
                    row.request.connection = dispatch->connection;
                }
                item.request() = std::move(row.request);
                item.flow = std::move(row.flow);
                if (&row == current)
                {
                    active = &item;
                }
                else
                {
                    ready.push_back(row.id, item);
                }
            }
        }
        return active;
    }

    bool short_reply(short_row& row, http::response& result, bool direct)
    {
        if (result.status < 200 || result.status > 599 || result.status == 204 || result.status == 205
            || result.status == 304 || result.body.empty()
            || result.body.size() > wire::engine<session>::inline_body_limit || !result.headers.empty()
            || !result.trailers.empty() || !prepare_buffered(result))
        {
            return false;
        }
        engine.submit_short_head(row.id, last_head.headers, last_encoding);
        row.body = std::move(result.body);
        if (!direct)
        {
            recycle_request(row.request);
        }
        return true;
    }

    void dispatch_short(
        short_queue::lease& guard,
        http::detail::handler_base::route_hint& hint,
        bool pair,
        const http::handler* origin,
        bool direct
    )
    {
        auto& rows = guard.rows;
        // The whole input was checked against this exact key before admission.
        // A synchronous read-only callback may copy the request. Keep its real
        // shared pointer in the active request and move it between callbacks.
        http::detail::handler_base::route_hint selected{hint.router, hint.direct};
        auto connection = direct ? dispatch->connection : nullptr;
        for (auto& row : rows)
        {
            if (direct)
            {
                row.request.connection = std::move(connection);
            }
            bool expanded = false;
            const auto* routed = row.site && !row.request.route_snapshot ? origin : nullptr;
            dispatch->start(
                row.id,
                std::move(row.request),
                {},
                0,
                true,
                [&](http::response& result, std::size_t)
                {
                    if (!short_reply(row, result, direct))
                    {
                        expanded = true;
                        auto* current = expand_rows(rows, &row);
                        respond(row.id, *current, result);
                    }
                    return true;
                },
                routed,
                direct ? &selected : &hint
            );
            if (expanded)
            {
                return;
            }
            if (row.body.empty())
            {
                // Asynchronous completion will find its stream by id.
                expand_rows(rows, &row);
                return;
            }
            if (direct)
            {
                connection = std::move(row.request.connection);
            }
        }
        if (engine.finish_short(rows, guard.held.framed, pair))
        {
            guard.keep = direct;
            application_streams = 0;
        }
        else
        {
            expand_rows(rows);
        }
    }

    bool try_short(
        std::span<const char> input,
        http::detail::handler_base::route_hint& hint,
        bool pair,
        auto more_input
    )
    {
        if (!dispatch || dispatch->reports || dispatch->active || application_streams || !ready.empty()
            || !last_head.length || !dispatch->completed.empty()
            || dispatch->io.profile() == resource_profile::low_memory || !last_head.generated_date || last_head.extra
            || accepted >= bounds.max_requests_per_connection)
        {
            return false;
        }
        static thread_local short_queue queue;
        if (queue.busy)
        {
            return false;
        }
        short_queue::lease guard{queue};
        auto& rows = guard.rows;
        const auto slots =
            std::min<std::size_t>({128, bounds.max_concurrent_handlers, bounds.max_requests_per_connection - accepted});
        const auto expected = dispatch->connection && dispatch->connection->secure ? 443U : 80U;
        const auto* root = http::detail::handler_access::get(dispatch->handle);
        const auto* origin = root ? root->origin_site() : nullptr;
        const auto* site_router = origin ? http::detail::handler_access::get(*origin) : nullptr;
        bool direct = hint.exact && hint.router && hint.direct && hint.direct->reads_request_sync;
        const auto collect = [&](std::int32_t id, auto views, std::size_t list_size, bool site)
        {
            auto& row = guard.next(id);
            row.fields = views.size();
            row.site = site;
            row.list_size = list_size;
            if (row.request.headers.size() != views.size() - 3)
            {
                row.request.headers.clear();
                make_request_fields(row.request, views.size());
            }
            copy_request_views(row.request, row.port, views);
            // Only the same immutable router, including a validated single
            // site, can attest that none of these requests are streaming.
            direct = direct && hint.router == (site && origin ? site_router : root) && !row.request.route_snapshot
                     && hint.exact->matches(row.request);
            return expected == row.port;
        };
        bool streaming = false;
        const auto admit = [&](short_row& row)
        {
            ++application_streams;
            ++accepted;
            if (row.request.target == "*")
            {
                row.request.form = http::target_form::asterisk;
            }
            first_head_timer.cancel();
            if (direct)
            {
                return;
            }
            row.request.connection = dispatch->connection;
            row.flow = select_flow(row.request);
            if (row.flow)
            {
                streaming = true;
                row.flow->end_input();
            }
        };
        if (!engine.collect_requests({input.data(), input.size()}, slots, rows, collect, admit))
        {
            return false;
        }
        queue.recent = true;
        const auto more = more_input();
        if (protocol_failure() != wire::no_error)
        {
            if (application_streams)
            {
                expand_rows(std::span(rows).first(application_streams), &rows[application_streams - 1]);
            }
            return true;
        }
        // A following TLS record can still reset a stream or change the
        // peer's settings. Parse it before invoking any handler.
        if (more || streaming)
        {
            expand_rows(rows);
        }
        else
        {
            dispatch_short(guard, hint, pair, origin, direct);
        }
        return true;
    }

    void receive(std::span<const char> input)
    {
        engine.receive({input.data(), input.size()});
        if (protocol_failure() != wire::no_error)
        {
            return;
        }
        rethrow();
    }
};

// The pump alone touches the HTTP/2 engine. The driver backpressures its output.
template <class Driver>
struct pump : private pace::detail::idle_cache
{
    session& state;
    Driver& driver;
    decltype(Driver::output)& output;
    const bool trim_idle;
    bool recent = false;
    std::size_t offset = 0;
    // Output bytes the transport has taken.
    std::uint64_t written = 0;
    bool eof = false;
    bool timeout = false;
    io_context::timer_handle settings_timer;

    pump(session& value, Driver& transport, io_context& io)
        : idle_cache(trim)
        , state(value)
        , driver(transport)
        , output(transport.output)
        , trim_idle(pace::detail::limits_for(io.profile()).trim_http2_buffers)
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

    static bool trim(idle_cache& entry) noexcept
    {
        auto& active = static_cast<pump&>(entry);
        if (std::exchange(active.recent, false))
        {
            return true;
        }
        if (active.driver.drained() && !active.output.size())
        {
            active.state.engine.trim_scratch(active.output);
        }
        return false;
    }

    ~pump()
    {
        settings_timer.cancel();
    }

    bool read_input(http::detail::handler_base::route_hint* hint = nullptr)
    {
        bool progress = driver.progress();
        if (!eof && driver.read_allowed() && state.engine.want_read())
        {
            for (unsigned attempt = 0; attempt < 4; ++attempt)
            {
                const auto count = driver.read();
                if (!count)
                {
                    break;
                }
                if (count->empty())
                {
                    eof = true;
                    break;
                }
                // A repeated synchronous request can finish in this read,
                // even on a connection with only one outstanding stream.
                constexpr auto minimum = wire::frame_header_size + 4;
                if (hint && count->size() >= minimum && (*count)[3] == static_cast<char>(wire::headers)
                    && (count->size() >= 8 * minimum || (hint->direct && hint->direct->reads_request_sync))
                    && (Driver::read_size == 0 || count->size() < Driver::read_size) && offset == output.size()
                    && driver.write_allowed() && driver.drained())
                {
                    bool pair = false;
                    if constexpr (requires { output.fit_data_to_write; })
                    {
                        pair = output.fit_data_to_write;
                    }
                    bool more = false;
                    const auto advance = [&]
                    {
                        if constexpr (Driver::read_size == 0)
                        {
                            more = attempt < 3 && state.protocol_failure() == wire::no_error && driver.start_read();
                        }
                        else
                        {
                            driver.release_input();
                        }
                        return more;
                    };
                    if (state.try_short(*count, *hint, pair, advance))
                    {
                        if (!more)
                        {
                            return true;
                        }
                        progress = true;
                        continue;
                    }
                }
                state.receive(*count);
                progress = true;
                if (count->size() < Driver::read_size || state.protocol_failure() != wire::no_error
                    || !state.engine.want_read())
                {
                    break;
                }
            }
            driver.release_input();
        }
        return progress;
    }

    bool write_output()
    {
        bool progress = false;
        if (offset == output.size() && driver.write_allowed())
        {
            // Only borrow storage after the previous writer has finished with every view.
            if constexpr (requires { output.fit_data_to_write; })
            {
                if (output.fit_data_to_write && output.synchronous_write && !state.streams().empty()
                    && output.bytes.capacity() < spare_framing.bytes.capacity())
                {
                    output.bytes.clear();
                    spare_framing.bytes.swap(output.bytes);
                }
            }
            state.engine.take_output(output, trim_idle);
            offset = 0;
            // An empty handoff means the previous write completed. Only
            // reclaim its storage after a whole quiet interval, and check
            // again in the callback in case a new send started meanwhile.
            if (!output.size() && !recent)
            {
                recent = true;
                watch();
            }
        }
        if (offset < output.size() && driver.write_allowed())
        {
            const auto count = driver.write(offset);
            if constexpr (std::same_as<Driver, tcp_driver>)
            {
                if (!offset)
                {
                    output.finish_borrow(count);
                }
            }
            // A fully sealed, borrowed TLS batch can already have
            // released all plaintext. The writer still owns the ciphertext.
            offset = output.size() ? offset + count : 0;
            written += count;
            progress = count != 0;
        }
        progress = driver.progress() || progress;
        if (state.blocked_output() && (offset != output.size() || !driver.drained()))
        {
            throw http::protocol_error("HTTP/2 output queue limit");
        }
        return progress;
    }

    bool step()
    {
        const bool received = read_input();
        return write_output() || received;
    }

    bool drained() const
    {
        return offset == output.size() && !state.engine.want_write() && driver.drained();
    }
};

// TLS notifications include timer and handler wakes. They do not interrupt
// a socket wait, so the pump can park directly without an intermediate task.
template <class Transport>
auto wait_driver(io_context&, tunnel_driver<Transport, true>& driver, const bool*, bool, const bool* = nullptr)
{
    return driver.wait();
}

template <class Driver>
task<void> wait_driver(
    io_context& io,
    Driver& driver,
    const bool* wake = nullptr,
    bool output_only = false,
    const bool* timeout = nullptr
)
{
    const auto interrupted = [&](const std::error_code& error)
    {
        const bool marked = (wake && *wake) || (timeout && *timeout);
        return marked && !io.stopped() && error == std::errc::operation_canceled;
    };
    try
    {
        if constexpr (requires { driver.wait(); })
        {
            co_await driver.wait();
        }
        else if (!output_only && driver.either_wait())
        {
            co_await owned_wait(io.wait_ready(driver.native_handle()));
        }
        else if (output_only || driver.write_wait())
        {
            co_await owned_wait(io.wait_writable(driver.native_handle()));
        }
        else
        {
            // Completing a response often cancels the parked h2c reader.
            // Inspect the result before constructing an exception for a real error.
            if (auto error = co_await net::socket_wait{io.wait_readable(driver.native_handle())};
                error && !interrupted(error.code()))
            {
                throw std::system_error(error.code());
            }
        }
    }
    catch (const std::system_error& error)
    {
        if (!interrupted(error.code()))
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
        if (!reset || state.application_streams != 0
            || (state.server && (!state.goaway || state.peer_error != wire::no_error)))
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
        co_await drive_transport(
            transport,
            [&](auto& driver) -> task<void>
            {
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
                        state.engine.terminate(wire::no_error);
                        terminating = true;
                        continue;
                    }
                    if (terminating && pending.drained())
                    {
                        break;
                    }
                    if (pending.eof)
                    {
                        throw http::protocol_error("HTTP/2 truncated response");
                    }
                    if (!terminating && !state.engine.want_read() && pending.drained())
                    {
                        throw http::protocol_error("HTTP/2 peer ended session before responses completed");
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
        );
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
            for (auto it = state.lingering.begin(); it != state.lingering.end();)
            {
                auto& [id, stream] = *it;
                if (stream.client().job->abandoned || stream.flow->input.empty())
                {
                    state.discard_input(stream);
                    it = state.lingering.erase(it);
                    --state.application_streams;
                }
                else
                {
                    state.return_credit(stream);
                    ++it;
                }
            }
            for (auto& [id, stream] : state.streams())
            {
                if (!stream.resetting && stream.client().job->abandoned)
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
                        state.finish_stream_data(id, stream);
                    }
                    if (!stream.resetting && std::exchange(flow.deferred, false))
                    {
                        stream.resume_data();
                    }
                }
            }
            if (pool.drain_requested)
            {
                state.stop_datagram_tunnels();
            }
            // Retiring the last wire-closed stream can make GOAWAY ready without any more socket activity.
            if (pool.drain_requested && pool.jobs.empty() && state.application_streams == 0 && !terminating)
            {
                state.engine.terminate(wire::no_error);
                terminating = true;
            }
            for (const auto& job : pool.jobs)
            {
                if (state.application_streams >= bounds.max_concurrent_streams)
                {
                    break;
                }
                if (!job->submitted && !job->done && !job->abandoned && state.engine.can_submit())
                {
                    job->submit(
                        [&]
                        {
                            if (!job->outgoing.connect_protocol.empty() && !state.engine.extended_connect())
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
            if (pool.on_settings && state.peer_settings)
            {
                const auto limit =
                    std::min<std::size_t>(bounds.max_concurrent_streams, state.engine.peer_concurrency_limit());
                pool.observe_settings(limit, state.engine.extended_connect());
            }
            if (state.goaway)
            {
                state.stop_datagram_tunnels();
                pool.retire();
            }
            pool.refresh();
            if (pending.eof
                || ((terminating || state.protocol_failure() != wire::no_error || !state.engine.want_read())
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
    co_await drive_transport(
        transport,
        [&](auto& driver) -> task<void>
        {
            co_await pooled_impl(pool, state, driver, bounds, scheme);
            // Only the tunnel driver can finish a write on its own. Clang 18 crashes on a requires-expression
            // here, because the nested lambda below captures the generic parameter.
            if constexpr (!std::same_as<std::remove_cvref_t<decltype(driver)>, tcp_driver>)
            {
                // Closing an idle pool can race a control-frame write. Let it finish before
                // the driver cancels its I/O group, so TLS can still send close_notify.
                if (!driver.drained() && pool.close_linger.count() > 0)
                {
                    co_await with_deadline(
                        deadline::after(pool.close_linger),
                        [&driver] { return driver.finish_write(); }
                    );
                }
            }
        }
    );
    co_await finish_transport(transport, state, pool.close_linger);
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
task<void> drive_server(
    session& state,
    http::http_dispatch& dispatch,
    Driver& driver,
    limits bounds,
    http::drain_signal* drain
)
{
    pump pending{state, driver, dispatch.io};
    // dispatch owns the static routes for the lifetime of this connection.
    // Match at dispatch, even if other heads arrived while the stream waited.
    http::detail::handler_base::route_key key;
    http::detail::handler_base::route_hint hint{.exact = &key};
    const auto* root = http::detail::handler_access::get(dispatch.handle);
    const auto* origin = root ? root->origin_site() : nullptr;
    bool wake = false;
    bool waiting = false;
    // A graceful stop sends GOAWAY once and lets the open streams finish.
    bool drain_due = drain && drain->requested();
    http::drain_signal::subscription drain_subscription{
        drain,
        [&]
        {
            drain_due = true;
            if (dispatch.wake)
            {
                dispatch.wake();
            }
        }
    };
    // One timer, armed for the earliest request or idle deadline, wakes the loop to enforce them.
    std::optional<std::chrono::steady_clock::time_point> idle_since;
    auto armed = std::chrono::steady_clock::time_point::max();
    io_context::timer_handle timeout_timer;
    bool timeouts_due = true;
    bool was_idle = false;
    auto scanned = state.accepted;
    // The send timeout: a timer ticking a quarter of it apart compares what was sent. It is armed only while
    // output waits for the transport or response data waits for flow-control credit, so neither a response that
    // leaves at once nor an idle open stream arms it.
    io_context::timer_handle send_timer;
    bool send_armed = false;
    bool send_due = false;
    std::chrono::steady_clock::time_point output_stalled{};
    std::uint64_t output_written = 0;
    std::chrono::steady_clock::time_point window_stalled{};
    std::uint64_t window_sent = 0;
    dispatch.wake = [&]
    {
        if (waiting && !wake)
        {
            wake = true;
            wake_driver(dispatch.io, driver);
        }
    };
    pace::http::close_http_dispatch close{dispatch};
    // Only a plain server reads synchronously on each turn. After would-block,
    // allow up to seven more bulk writes before checking for new streams or resets.
    constexpr unsigned max_output_turns = 7;
    unsigned output_turns = 0;
    for (;;)
    {
        wake = false;
        bool progress = false;
        if constexpr (std::same_as<Driver, tcp_driver>)
        {
            // A sibling may already be completing in this ready batch. Defer
            // only until the end of the batch, before borrowing wire buffers.
            if (!dispatch.failure && !pending.eof && !state.goaway && !drain_due && !send_due && !timeouts_due
                && state.can_gather_small_replies() && pending.drained())
            {
                co_await socket_completion_access::after_ready{dispatch.io.yield()};
            }
        }
        if (dispatch.failure)
        {
            std::rethrow_exception(dispatch.failure);
        }
        progress = !dispatch.completed.empty();
        state.finish_handlers();
        if (std::exchange(dispatch.stream_activity, false))
        {
            for (auto& [id, stream] : state.lingering)
            {
                state.return_credit(stream);
            }
            for (auto& [id, stream] : state.streams())
            {
                if (!stream.flow || stream.resetting)
                {
                    continue;
                }
                auto& flow = *stream.flow;
                state.return_credit(id, stream);

                for (const auto& interim : flow.informational)
                {
                    state.inform(id, interim);
                }
                flow.informational.clear();
                if (flow.head)
                {
                    state.respond(id, stream, *flow.head, true);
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
                                auto& extra = stream.extension();
                                take_trailers(extra.trailers, flow.outgoing_trailers, extra.trailer_limits(bounds));
                            }
                            catch (const std::logic_error&)
                            {
                                state.reset(id, stream, wire::internal_error);
                                continue;
                            }
                        }
                        stream.mark_data_finished();
                    }
                    if (std::exchange(flow.deferred, false))
                    {
                        stream.resume_data();
                    }
                }
            }
            progress = true;
        }
        const bool idle = state.idle_timeout && !state.goaway && state.application_streams == 0 && !dispatch.active;
        // Later uploads cannot precede an armed request deadline. An
        // exchange completed by HEADERS only matters to the idle timer.
        const bool opened = std::exchange(scanned, state.accepted) != state.accepted;
        const bool timer_fired = std::exchange(timeouts_due, false);
        const bool upload = std::exchange(state.new_upload, false);
        if ((state.request_timeout || state.idle_timeout)
            && (timer_fired || idle != was_idle || (idle && opened)
                || (upload && armed == std::chrono::steady_clock::time_point::max())))
        {
            was_idle = idle;
            const auto now = std::chrono::steady_clock::now();
            auto next = std::chrono::steady_clock::time_point::max();
            if (state.request_timeout && !idle && (upload || timer_fired))
            {
                for (auto& [id, stream] : state.streams())
                {
                    if (!stream.received_head || stream.incoming_complete || stream.resetting || stream.connect_request)
                    {
                        continue;
                    }
                    const auto due = stream.opened + *state.request_timeout;
                    if (due <= now)
                    {
                        state.reset(id, stream, wire::cancel);
                        progress = true;
                    }
                    else
                    {
                        next = std::min(next, due);
                    }
                }
            }
            if (idle)
            {
                // A buffered exchange can open and close entirely between two scans.
                idle_since = opened ? now : idle_since.value_or(now);
                const auto due = *idle_since + *state.idle_timeout;
                if (due <= now)
                {
                    // Idle past the limit: GOAWAY, then close once the output drains.
                    state.engine.terminate(wire::no_error);
                    state.goaway = true;
                    progress = true;
                }
                else
                {
                    next = std::min(next, due);
                }
            }
            else
            {
                idle_since.reset();
            }
            // An earlier idle timer can recheck the extended deadline when it fires.
            if (next != armed && (!idle || timer_fired || next < armed))
            {
                timeout_timer.cancel();
                armed = next;
                if (next != std::chrono::steady_clock::time_point::max())
                {
                    timeout_timer = dispatch.io.call_at(
                        next,
                        [&]
                        {
                            timeouts_due = true;
                            dispatch.wake();
                        }
                    );
                }
            }
        }
        if (std::exchange(send_due, false) && state.send_timeout)
        {
            send_armed = false;
            const auto now = std::chrono::steady_clock::now();
            if (pending.offset < pending.output.size() || !driver.drained())
            {
                if (output_stalled == std::chrono::steady_clock::time_point{} || pending.written != output_written)
                {
                    output_stalled = now;
                    output_written = pending.written;
                }
                else if (now - output_stalled >= *state.send_timeout)
                {
                    // The peer takes nothing, so neither a reset nor GOAWAY would reach it.
                    throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP/2 send timeout expired");
                }
            }
            else
            {
                output_stalled = {};
            }
            // The connection window: closed, with data waiting, and nothing sent since. Every stream is stuck
            // behind it, so the connection ends: GOAWAY, and the streams that wait are reset.
            if (!state.awaits_connection_credit())
            {
                window_stalled = {};
            }
            else if (
                window_stalled == std::chrono::steady_clock::time_point{}
                || state.engine.sent_data_bytes() != window_sent
            )
            {
                window_stalled = now;
                window_sent = state.engine.sent_data_bytes();
            }
            else if (now - window_stalled >= *state.send_timeout)
            {
                window_stalled = {};
                for (auto& [id, stream] : state.streams())
                {
                    if (session::has_response_data(stream))
                    {
                        state.reset(id, stream, wire::cancel);
                    }
                }
                if (!state.goaway)
                {
                    state.engine.terminate(wire::no_error);
                    state.goaway = true;
                }
                progress = true;
            }
            for (auto& [id, stream] : state.streams())
            {
                if (!session::awaits_credit(stream))
                {
                    if (stream.extra)
                    {
                        stream.extra->stalled = {};
                    }
                    continue;
                }
                auto& waiting_credit = stream.extension();
                if (waiting_credit.stalled == std::chrono::steady_clock::time_point{}
                    || stream.last_service != waiting_credit.stalled_service)
                {
                    waiting_credit.stalled = now;
                    waiting_credit.stalled_service = stream.last_service;
                }
                else if (now - waiting_credit.stalled >= *state.send_timeout)
                {
                    state.reset(id, stream, wire::cancel);
                    progress = true;
                }
            }
        }
        if (drain_due && !state.goaway)
        {
            state.engine.terminate(wire::no_error);
            state.goaway = true;
            progress = true;
        }
        const bool deferred_read = output_turns != 0;
        const bool received = !deferred_read && pending.read_input(&hint);
        progress = progress || received;
        // An immediately completed handler frees its slot in this turn. Keep the original per-turn budget.
        const auto concurrency = std::min(bounds.max_concurrent_handlers, bounds.max_concurrent_streams);
        const auto slots = concurrency - dispatch.active;
        for (std::size_t i = 0; i < slots && !state.ready.empty(); ++i)
        {
            auto [id, item] = state.ready.pop_front();
            progress = true;
            if (item.resetting)
            {
                continue;
            }
            // Decide after parsing the input batch. A lone stream can fill a
            // whole write, while multiplexed streams can each supply half.
            if (auto& flow = item.flow; flow && flow->borrow_output)
            {
                flow->preferred_input =
                    state.streams().size() == 1 ? wire::preferred_payload : wire::preferred_payload / 2;
            }
            const auto* routed = dispatch.reports
                                     ? item.delivery.begin(*dispatch.reports, item.request(), item.received_bytes)
                                 : item.site_host && !item.flow && !item.request().route_snapshot ? origin
                                                                                                  : nullptr;
            dispatch.start(
                id,
                std::move(item.request()),
                item.flow,
                std::exchange(item.buffered, 0),
                !item.flow,
                [&](http::response& reply, std::size_t bytes)
                {
                    state.buffered -= bytes;
                    state.respond(id, item, reply);
                    return true;
                },
                routed,
                dispatch.reports ? nullptr : &hint
            );
        }
        state.finish_handlers();
        const auto before = pending.written;
        const bool wrote = pending.write_output();
        progress = progress || wrote;
        if constexpr (std::same_as<Driver, tcp_driver>)
        {
            // Count actual writes, not queued DATA. Small replies, partial tails and
            // flow-control stalls should return to the usual input-first order.
            if (!received && !pending.eof && state.engine.want_read() && output_turns < max_output_turns
                && pending.written - before >= wire::default_frame_size && !state.engine.credit_starved()
                && state.engine.connection_send_window() > 0)
            {
                ++output_turns;
            }
            else
            {
                output_turns = 0;
            }
            if (deferred_read && !wrote)
            {
                // No output to keep the loop running. Check input before arming a wait.
                progress = pending.read_input() || progress;
            }
        }
        if (state.goaway)
        {
            state.stop_datagram_tunnels();
        }
        if (state.protocol_failure() != wire::no_error && pending.drained())
        {
            break;
        }
        if (pending.eof)
        {
            // TCP FIN closes only the peer's send direction. Preserve
            // complete requests and replies that fit existing credit.
            for (const auto& [id, stream] : state.streams())
            {
                (void)id;
                if (stream.received_head && !stream.incoming_complete)
                {
                    throw http::protocol_error("HTTP/2 truncated request");
                }
            }
            if (state.application_streams == 0 && pending.drained())
            {
                break;
            }
        }
        else if ((state.goaway || !state.engine.want_read()) && state.application_streams == 0 && pending.drained())
        {
            break;
        }
        if (!progress && state.send_timeout && !send_armed
            && (pending.offset < pending.output.size() || !driver.drained() || state.engine.credit_starved()))
        {
            send_armed = true;
            send_timer = dispatch.io.call_after(
                std::max(*state.send_timeout / 4, std::chrono::milliseconds(1)),
                [&]
                {
                    send_due = true;
                    dispatch.wake();
                }
            );
        }
        if (progress)
        {
            co_await dispatch.io.yield();
            if constexpr (requires { driver.resume_write(); })
            {
                driver.resume_write();
            }
        }
        else if (!pending.eof && state.engine.want_read())
        {
            waiting = true;
            co_await wait_driver(dispatch.io, driver, &wake, false, &pending.timeout);
            waiting = false;
        }
        else if (pending.offset < pending.output.size() || !driver.drained())
        {
            // There can be no new TLS input or HTTP/2 WINDOW_UPDATE
            // after EOF; watching readability would spin indefinitely.
            if (!driver.write_wait())
            {
                throw http::protocol_error("HTTP/2 EOF blocked response output");
            }
            waiting = true;
            co_await wait_driver(dispatch.io, driver, &wake, true);
            waiting = false;
        }
        else if (dispatch.active)
        {
            bool reset = false;
            for (auto& [id, stream] : state.streams())
            {
                if (!stream.resetting && stream.flow && !stream.flow->output.empty()
                    && (state.engine.connection_send_window() <= 0 || stream.send_window <= 0))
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

void validate_server_options(const server_options& options)
{
    for (const auto& timeout : {options.idle_timeout, options.request_timeout, options.send_timeout})
    {
        if (timeout && timeout->count() <= 0)
        {
            throw std::invalid_argument("HTTP/2 server timeouts must be positive");
        }
    }
}

template <class Stream>
task<void> serve_impl(
    Stream transport,
    http::handler handle,
    server_options options,
    std::string pre_read = {},
    deadline first_head = {},
    http::drain_signal* drain = nullptr
)
{
    validate_server_options(options);
    const auto bounds = options.bounds;
    session state(true, bounds);
    state.engine.parse_errors = drain && drain->counts ? &drain->counts->http2_errors : nullptr;
    state.idle_timeout = options.idle_timeout;
    state.request_timeout = options.request_timeout;
    state.send_timeout = options.send_timeout;
    auto dispatch = std::make_shared<pace::http::http_dispatch>(
        transport.context(),
        std::move(handle),
        co_await this_task::cancellation()
    );
    dispatch->on_error = std::move(options.on_error);
    state.dispatch = dispatch.get();
    dispatch->connect_tunnels = true;
    if (first_head.time() != deadline::clock::time_point::max())
    {
        state.first_head_timer = transport.context().call_at(first_head.time(), [&transport] { transport.close(); });
    }
    std::exception_ptr failure;
    try
    {
        // A small control frame must not hold up responses on other streams
        // until the peer's delayed ACK arrives. Leave non-TCP transports alone.
        if constexpr (std::same_as<Stream, tcp::stream>)
        {
            transport.set_no_delay();
            if (detail::proxy_policy::pending(transport))
            {
                co_await transport.prepare_proxy_header();
            }
        }
#ifdef PACE_HAS_TLS
        else if (auto* socket = tls::detail::driver::tcp_transport(transport))
        {
            socket->set_no_delay();
        }
#endif
        dispatch->connection = http::describe_connection(transport);
        if (!pre_read.empty())
        {
            state.receive(pre_read);
            std::string().swap(pre_read);
        }
        co_await drive_transport<true>(
            transport,
            [&](auto& driver) { return drive_server(state, *dispatch, driver, bounds, drain); }
        );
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
task<void> isolated(Stream stream, http::handler handle, server_options options)
{
    try
    {
        co_await serve_impl(std::move(stream), std::move(handle), std::move(options));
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
    channel<bool> settings;
    std::exception_ptr failure;

    impl(io_context& io, std::string name, limits bounds)
        : pool_connection(io)
        , authority(std::move(name))
        , finished(io, 1)
        , settings(io, 1)
    {
        capacity = bounds.max_concurrent_streams;
        request_limit = bounds.max_requests_per_connection;
        body_limit = bounds.max_streamed_body_bytes;
        on_settings = [this] { settings.close(); };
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
        self->settings.close();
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
        if (job->reschedule)
        {
            throw http::request_refused("HTTP/2 connection retired before request submission");
        }
        throw http::protocol_error("HTTP/2 connection closed before response");
    }

    static task<void> upload(http::stream_exchange& flow, http::request_stream& body)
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
            throw std::invalid_argument("HTTP/2 upload shorter than its declared length");
        }
        if (body.trailers)
        {
            flow.outgoing_trailers = body.trailers();
        }
        flow.finished = flow.write_finished = true;
        flow.resume = true;
        flow.wake();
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
            http::detail::streaming_function{},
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
            throw std::logic_error("HTTP/2 connection request limit");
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

    static task<std::optional<http::tunnel>> connect_tunnel(
        std::shared_ptr<impl> self,
        http::request outgoing,
        bool datagrams = false,
        http::response* forwarded = nullptr,
        const http::streamed_response_handler& receive = {},
        const http::response_head_handler& informational = {}
    )
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (outgoing.method != "CONNECT")
        {
            throw std::invalid_argument("HTTP/2 tunnel requires CONNECT");
        }
        auto job = std::make_shared<http::pool_request>(self->io, std::move(outgoing), self->authority);
        auto& response_head = enable_streaming(self, *job, {});
        if (informational)
        {
            job->informational.emplace(self->io, http::stream_exchange::max_informational);
        }
        job->flow->datagram_protocol = datagrams;
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        client_tunnel stream(self, job);
        co_await job->deliver_informational(informational);
        auto head = co_await response_head.receive();
        if (!head)
        {
            (void)co_await reply(job);
            throw http::protocol_error("HTTP/2 tunnel ended before its response head");
        }
        if (head->status >= 300)
        {
            if (forwarded)
            {
                auto& flow = *job->flow;
                if (!flow.closed)
                {
                    co_await flow.finish_output({});
                }
                if (receive)
                {
                    co_await flow.deliver_response(*head, receive);
                }
                *forwarded = co_await reply(job);
                forwarded->trailers = std::move(flow.trailers);
                co_return std::nullopt;
            }
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "HTTP/2 CONNECT returned " + std::to_string(head->status)
            );
        }
        if (datagrams)
        {
            http::datagram_access::validate(*head, job->outgoing.connect_protocol != "connect-udp");
        }
        if (forwarded)
        {
            *forwarded = std::move(*head);
        }
        co_return http::tunnel::own(std::move(stream));
    }

    static task<http::tunnel> open_bytes(std::shared_ptr<impl> self, http::request request)
    {
        auto stream = co_await connect_tunnel(std::move(self), std::move(request));
        co_return http::require_open_tunnel(std::move(stream));
    }

    static task<std::pair<http::response, std::optional<http::tunnel>>> open_forwarded(
        std::shared_ptr<impl> self,
        http::request request,
        http::streamed_response_handler receive,
        http::response_head_handler informational
    )
    {
        http::response head;
        auto stream =
            co_await connect_tunnel(std::move(self), std::move(request), false, &head, receive, informational);
        co_return std::pair{std::move(head), std::move(stream)};
    }

    static task<http::datagram_tunnel> open_packets(std::shared_ptr<impl> self, http::request request)
    {
        http::datagram_access::prepare(request);
        auto stream = co_await connect_tunnel(std::move(self), std::move(request), true);
        co_return http::datagram_tunnel(http::require_open_tunnel(std::move(stream)));
    }

    static task<http::response> exchange(std::shared_ptr<impl> self, http::request message, http::request_stream body)
    {
        check_request(self);
        (co_await this_task::cancellation()).throw_if_cancelled();
        if (!body.receive && (body.upload || body.content_length || body.trailers || message.method == "CONNECT"))
        {
            throw std::invalid_argument("HTTP/2 streaming requires a response handler");
        }
        const auto job = std::make_shared<http::pool_request>(self->io, std::move(message), self->authority);
        if (body.receive)
        {
            enable_streaming(self, *job, body.content_length);
        }
        if (body.informational)
        {
            job->informational.emplace(self->io, http::stream_exchange::max_informational);
        }
        self->jobs.push_back(job);
        ++self->issued;
        self->notify();
        try
        {
            if (!job->flow)
            {
                co_await job->deliver_informational(body.informational);
                co_return co_await reply(job);
            }
            auto& flow = *job->flow;
            co_return co_await with_task_group(
                [&](task_group& group) -> task<http::response>
                {
                    flow.cancellation.link(group.token());
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            try
                            {
                                auto sender = upload(flow, body);
                                co_await task_access::bind(std::move(sender), flow.cancellation.token());
                            }
                            catch (const std::system_error& error)
                            {
                                if (error.code() != std::errc::operation_canceled || !flow.closed || !flow.eof)
                                {
                                    throw;
                                }
                            }
                        }
                    );
                    co_await job->deliver_informational(body.informational);
                    auto head = co_await flow.response_head->receive();
                    if (head)
                    {
                        co_await flow.deliver_response(*head, body.receive);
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
            if (job->failure)
            {
                std::rethrow_exception(job->failure);
            }
            if (job->reschedule)
            {
                throw http::request_refused("HTTP/2 connection retired before request submission");
            }
            throw;
        }
    }

    static task<void> drain(std::shared_ptr<impl> self, std::chrono::milliseconds linger)
    {
        if (!self || io_context::current() != &self->io)
        {
            throw std::logic_error("HTTP/2 connection used outside its context");
        }
        if (linger.count() < 0)
        {
            throw std::invalid_argument("negative HTTP/2 close linger");
        }
        self->close_linger = linger;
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

connection::connection(http::tunnel transport, std::string authority, http::scheme scheme, limits bounds)
    : state_(
          impl::start(
              std::move(transport),
              std::move(authority),
              bounds,
              scheme == http::scheme::https ? "https" : "http"
          )
      )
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

task<http::response> connection::request(http::request outgoing, http::request_stream body)
{
    return impl::exchange(state_, std::move(outgoing), std::move(body));
}

task<http::tunnel> connection::open_tunnel(http::request outgoing)
{
    return impl::open_bytes(state_, std::move(outgoing));
}

task<http::datagram_tunnel> connection::open_datagrams(http::request outgoing)
{
    return impl::open_packets(state_, std::move(outgoing));
}

task<void> connection::close_gracefully(std::chrono::milliseconds linger)
{
    return impl::drain(state_, linger);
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

task<void> connection_access::settings(connection& client)
{
    const auto& state = *client.state_;
    (void)co_await client.state_->settings.receive();
    if (!state.settings_ready)
    {
        if (state.failure)
        {
            std::rethrow_exception(state.failure);
        }
        throw http::protocol_error("HTTP/2 connection closed before SETTINGS");
    }
}

std::optional<std::size_t> connection_access::capacity(const connection& client) noexcept
{
    const auto& state = *client.state_;
    if (!client.is_open() || state.issued >= state.request_limit)
    {
        return std::nullopt;
    }
    return state.peer_capacity;
}

bool connection_access::extended_connect(const connection& client) noexcept
{
    return client.state_->extended_connect;
}

task<std::pair<http::response, std::optional<http::tunnel>>> connection_access::open_tunnel(
    connection& client,
    http::request request,
    http::streamed_response_handler receive,
    http::response_head_handler informational
)
{
    return connection::impl::open_forwarded(
        client.state_,
        std::move(request),
        std::move(receive),
        std::move(informational)
    );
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

task<void> drive_pool(http::pool_connection& pool, http::tunnel transport, limits bounds, http::scheme scheme)
{
    return pooled(pool, std::move(transport), bounds, scheme == http::scheme::https ? "https" : "http");
}
#ifdef PACE_HAS_TLS
task<void> drive_pool(http::pool_connection& pool, tls::stream transport, limits bounds)
{
    if (transport.selected_protocol() != "h2")
    {
        throw std::invalid_argument("HTTP/2 requires negotiated ALPN h2");
    }
    return pooled(pool, std::move(transport), bounds, "https");
}
#endif

task<void> serve_connection(tcp::stream transport, http::handler handle, server_options options)
{
    return serve_impl(std::move(transport), std::move(handle), std::move(options));
}

task<void> serve_prefixed_http2(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::string pre_read,
    deadline first_head,
    http::drain_signal* drain
)
{
    return serve_impl(std::move(stream), std::move(handle), std::move(options), std::move(pre_read), first_head, drain);
}

task<void> serve(tcp::listener& listener, http::handler handle, server_options options)
{
    validate_server_options(options);
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            try
            {
                for (;;)
                {
                    (void)group.spawn(isolated(co_await listener.accept(), handle, options));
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
        throw std::invalid_argument("HTTP/2 requires negotiated ALPN h2");
    }
    return exchange_impl(std::move(transport), std::move(authority), std::move(requests), bounds, "https");
}

task<void> serve_gateway_http2(
    tls::stream stream,
    http::handler handle,
    server_options options,
    deadline first_head,
    http::drain_signal* drain
)
{
    return serve_impl(std::move(stream), std::move(handle), std::move(options), {}, first_head, drain);
}

task<void> serve_connection(tls::stream transport, http::handler handle, server_options options)
{
    if (transport.selected_protocol() != "h2")
    {
        throw std::invalid_argument("HTTP/2 requires negotiated ALPN h2");
    }
    return serve_impl(std::move(transport), std::move(handle), std::move(options));
}

namespace
{
task<void> secure_connection(tls::stream transport, http::handler handle, server_options options)
{
    try
    {
        co_await transport.handshake();
        co_await serve_connection(std::move(transport), std::move(handle), options);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed peer only ends its connection
    {
        // A failed handshake or malformed peer must not stop the listener.
    }
}
} // namespace

task<void> serve(
    tcp::listener& listener,
    const tls::config& configuration,
    http::handler handle,
    server_options options
)
{
    validate_server_options(options);
    co_await pace::http::serve_group(
        [&](task_group& group) -> task<void>
        {
            try
            {
                for (;;)
                {
                    (void)group.spawn(
                        secure_connection(tls::stream(co_await listener.accept(), configuration), handle, options)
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
