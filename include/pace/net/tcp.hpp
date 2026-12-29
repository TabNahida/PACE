#pragma once

#include <pace/net/buffer.hpp>
#include <pace/net/client_options.hpp>
#include <pace/net/ip.hpp>
#include <pace/net/socket_options.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/platform.hpp>
#include <pace/runtime/task.hpp>
#include <pace/runtime/this_context.hpp>
#include <pace/runtime/unique_function.hpp>

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::local
{
class stream;
class listener;
} // namespace pace::local

namespace pace::proxy
{
class stream;
} // namespace pace::proxy

namespace pace::proxy_protocol
{
struct header;
} // namespace pace::proxy_protocol

namespace pace::detail
{
struct proxy_policy;
struct interruptible_access;
} // namespace pace::detail

namespace pace::tls
{
class stream;
} // namespace pace::tls

namespace pace::tcp
{
/// A TCP address: numeric, unbracketed IPv4/IPv6 (resolve host names through pace::dns) and a port.
/// Invalid input throws std::invalid_argument when the endpoint is used. Use scope_id for an IPv6 interface
/// index; textual %zone suffixes are rejected.
struct endpoint
{
    /// Numeric IPv4 or IPv6 address.
    std::string address = "127.0.0.1";
    /// Port; 0 on a listener picks a free port.
    std::uint16_t port = 0;
    /// Must match `address` unless unspecified; inspection reports the concrete family.
    address_family family = address_family::unspecified;
    /// IPv6 interface index; must be 0 for IPv4.
    std::uint32_t scope_id = 0;
};

/// Require a PROXY v1 or v2 header from one of these numeric CIDR networks.
struct proxy_protocol_options
{
    std::vector<std::string> trusted_sources{};
    std::chrono::milliseconds timeout{1000};
    std::size_t max_header_bytes = 4096;
};

/// Options for listener construction.
struct listen_options
{
    /// SO_REUSEPORT_LB or SO_REUSEPORT; throws std::system_error(operation_not_supported) where neither exists.
    bool reuse_port = false;
    /// Pending-connection queue length; must be positive (std::invalid_argument otherwise).
    int backlog = 1024;
    /// Sets IPV6_V6ONLY on an IPv6 endpoint. Set false for explicit dual-stack; must stay true on IPv4.
    bool ipv6_only = true;
    socket_options socket{};
    std::optional<proxy_protocol_options> proxy_protocol{};
};

/// Move-only, context-affine TCP socket. The context must outlive the socket.
/// One read and one write may be outstanding concurrently. Buffers must remain
/// valid until their operation completes. close() must run on the owning loop
/// (or before/after run()); it cancels outstanding operations before closing.
/// Move a socket only when it has no outstanding operations.
class stream
{
public:
    /// Creates an unconnected IPv4 socket whose family follows the first connect(). Throws std::system_error.
    explicit stream(io_context& context);
    /// Creates an unconnected socket of a fixed family (`unspecified` behaves like the one-argument form).
    stream(io_context& context, address_family family);
    /// Takes ownership of an idle native IPv4/IPv6 TCP stream on success. On failure the caller owns fd.
    [[nodiscard]] static stream adopt(io_context& context, native_socket_type fd);
    /// Closes the socket.
    ~stream();
    /// Moves the handle; only while idle. The source keeps its context but owns no handle; move assignment
    /// closes the destination's previous socket first.
    stream(stream&& other) noexcept;
    stream& operator=(stream&& other) noexcept;
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    /// Connects to a numeric endpoint; one attempt per stream (a second throws std::logic_error). Throws
    /// std::system_error on failure, including address_family_not_supported for an explicit-family mismatch.
    task<void> connect(endpoint destination, connect_options options = {});
    task<result<void>> connect(as_result_t, endpoint destination, connect_options options = {});
    /// Completes when at least one byte was read and returns the count; 0 with a nonempty buffer means EOF. The
    /// buffer is borrowed until completion. One read may be outstanding (std::logic_error otherwise).
    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<result<std::size_t>> read_some(as_result_t, std::span<std::byte> buffer);
    /// Fills the buffer or throws std::system_error(connection_reset) on premature EOF. A failed read may have
    /// filled a prefix; no bytes beyond buffer.size() are consumed.
    task<void> read_exact(std::span<std::byte> buffer);
    /// Owned convenience result with a pre-allocation bound (1 MiB by default); throws std::length_error
    /// before allocating when `size > maximum`.
    task<std::vector<std::byte>> read_exact(std::size_t size, std::size_t maximum = std::size_t{1024} * 1024);
    /// Completes when the OS has accepted every byte of `bytes`, which stay borrowed until then. One write may be
    /// outstanding (std::logic_error otherwise). Text: `write_all(pace::as_bytes(text))`.
    task<void> write_all(std::span<const std::byte> bytes);
    task<result<void>> write_all(as_result_t, std::span<const std::byte> bytes);
    /// Sends FIN (shutdown(SHUT_WR)): the peer reads EOF while this side can still read. Completes at once; throws
    /// std::system_error. Do not overlap a write.
    task<void> shutdown_write();

    /// Sets or clears TCP_NODELAY. Call before run() or on the owning loop; throws std::system_error.
    void set_no_delay(bool enabled = true);
    /// Half-close the send side, then discard peer input until EOF, `linger` or `discard_limit`, and close the
    /// socket. This lets queued output reach peers before unread input can cause a reset. Reaching a bound is normal
    /// completion; a zero linger closes right after the FIN. `linger` is a protocol linger, not a deadline: the
    /// enclosing boundary still bounds the call. A negative linger throws std::invalid_argument before anything is
    /// sent. Must have no other operations outstanding; errors and cancellation close it and propagate.
    task<void> close_gracefully(
        std::chrono::milliseconds linger = std::chrono::milliseconds(100),
        std::size_t discard_limit = std::size_t{64} * 1024
    );
    /// Idempotent. Cancels pending waits and closes the handle; keep the object alive until they resume.
    void close() noexcept;

    /// The borrowed native socket; do not close it or change its blocking mode.
    [[nodiscard]] native_socket_type native_handle() const noexcept
    {
        return fd_;
    }

    /// The owning context.
    [[nodiscard]] io_context& context() const noexcept
    {
        return *context_;
    }

    /// Whether the stream owns a handle; not whether the connection is healthy.
    [[nodiscard]] bool is_open() const noexcept
    {
        return fd_ != invalid_socket;
    }

    /// The local address and port of the native socket. Throws std::system_error.
    [[nodiscard]] endpoint local_endpoint() const;
    /// The peer reported by a trusted PROXY header, or the socket peer. Throws std::logic_error while a PROXY header
    /// is still pending (await prepare_proxy_header() or a first read), so the proxy's own address is never mistaken
    /// for the client's, and std::system_error for OS failures.
    [[nodiscard]] endpoint remote_endpoint() const;

    /// Read and validate a pending PROXY header before inspecting metadata or using the native handle.
    /// The first nonempty read also does this. Malformed or missing headers close the stream and report an error.
    task<void> prepare_proxy_header();

    /// Metadata from a trusted PROXY header, including LOCAL and unknown TLVs. Null while the header is pending and
    /// when the listener does not use PROXY.
    [[nodiscard]] std::shared_ptr<const proxy_protocol::header> proxy_header() const noexcept
    {
        return proxy_header_;
    }

    /// Destination before NAT redirect (Linux netfilter or BSD/macOS PF). Requires a matching state entry.
    /// For a Linux TPROXY socket, local_endpoint() already contains the unmodified destination.
    [[nodiscard]] endpoint original_destination() const;

private:
    template <bool with_result>
    task<result_access::value<with_result, void>> connect_impl(
        endpoint destination,
        connect_options options,
        std::span<const std::byte> first_write = {}
    );
    friend struct exchange_access;
    struct read_storage;
    struct posted_read;
    task<std::size_t> read_interruptible(std::span<std::byte> buffer);
    task<std::size_t> read_interruptible(read_storage& storage);
    template <bool with_result, bool deferred = false>
    task<result_access::value<with_result, std::size_t>> read_impl(
        std::span<std::byte> buffer,
        bool completion = true,
        read_storage* storage = nullptr
    );
    friend struct gather_write;
    template <bool with_result, bool gathered = false>
    task<result_access::value<with_result, void>> write_impl(
        std::span<const std::byte> bytes,
        std::span<const std::byte> tail = {},
        std::size_t* progress = nullptr
    );
    // The TCP peer from getpeername, ignoring any PROXY header.
    [[nodiscard]] endpoint socket_peer() const;
    friend class listener;
    friend struct accepted_socket;
    friend struct idle_probe;
    friend struct read_hint;
    friend class pace::local::stream;
    friend class pace::tls::stream;
    friend class pace::proxy::stream;
    friend struct detail::proxy_policy;
    friend struct splice_access;
    friend struct pace::detail::interruptible_access;
    // A short read commonly drains a socket. Wait for level readiness before
    // the next attempt instead of issuing a predictable failing recv syscall.
    bool read_may_be_ready_ = true;
    bool prefetch_reads_ = false;
    stream(io_context& context, native_socket_type fd, address_family family) noexcept;
    io_context* context_;
    native_socket_type fd_ = invalid_socket;
    bool adopted_ = false;
    address_family family_ = address_family::ipv4;
    bool automatic_family_ = true;
    bool connect_started_ = false;
    bool no_delay_ = false;
    bool reading_ = false;
    bool writing_ = false;
    std::shared_ptr<const proxy_protocol::header> proxy_header_;
    std::shared_ptr<const detail::proxy_policy> pending_proxy_policy_;
    std::chrono::steady_clock::time_point proxy_deadline_{};
};

/// Connects a new stream on the running context, under the supplied client budget.
task<stream> connect(endpoint destination, client_options options = {});
task<result<stream>> connect(as_result_t, endpoint destination, client_options options = {});

#ifdef PACE_HAS_DNS
struct hostname_access
{
    static task<stream> connect(std::string hostname, std::uint16_t port, client_options options);
};

/// Connect by hostname, resolving both families concurrently and staggering connection attempts.
template <std::convertible_to<std::string> Host>
task<stream> connect(Host&& hostname, std::uint16_t port, client_options options = {})
{
    return hostname_access::connect(std::forward<Host>(hostname), port, std::move(options));
}

template <std::convertible_to<std::string> Host>
task<result<stream>> connect(as_result_t, Host&& hostname, std::uint16_t port, client_options options = {})
{
    return as_result(connect(std::forward<Host>(hostname), port, std::move(options)));
}
#endif

/// Move-only, context-affine listening socket. The context must outlive it; one accept() may be outstanding.
class listener
{
public:
    /// Creates, binds and listens synchronously. Throws std::invalid_argument for invalid input and
    /// std::system_error for OS failures.
    listener(io_context& context, endpoint endpoint, listen_options options = {});
    /// Takes ownership of an idle native IPv4/IPv6 TCP listener on success. On failure the caller owns fd.
    [[nodiscard]] static listener adopt(io_context& context, native_socket_type fd);
    /// Closes the listener; accepted streams are not affected.
    ~listener();
    /// Moves the handle; only while no accept() is pending. Move assignment closes the previous socket.
    listener(listener&& other) noexcept;
    listener& operator=(listener&& other) noexcept;
    listener(const listener&) = delete;
    listener& operator=(const listener&) = delete;

    /// Waits for one connection and returns it as a stream on the listener's context. Skips aborted connections
    /// and backs off on descriptor exhaustion; other failures throw std::system_error. When PROXY is enabled,
    /// skips untrusted peers and returns trusted streams with header validation pending.
    task<stream> accept();
    task<result<stream>> accept(as_result_t);
    /// The bound address and actual port. Throws std::system_error.
    [[nodiscard]] endpoint local_endpoint() const;

    /// The owning context.
    [[nodiscard]] io_context& context() const noexcept
    {
        return *context_;
    }

    /// The borrowed native socket.
    [[nodiscard]] native_socket_type native_handle() const noexcept
    {
        return fd_;
    }

    /// Whether the listener owns a handle.
    [[nodiscard]] bool is_open() const noexcept
    {
        return fd_ != invalid_socket;
    }

    /// Idempotent. Cancels a pending accept() and closes the handle.
    void close() noexcept;

private:
    template <bool with_result>
    task<result_access::value<with_result, stream>> accept_impl();
    friend class pace::local::listener;
    listener(io_context& context, native_socket_type fd, address_family family) noexcept;
    io_context* context_;
    native_socket_type fd_ = invalid_socket;
    bool adopted_ = false;
    address_family family_ = address_family::ipv4;
    unsigned accept_attempts_ = 0;
    cancellation_source* accept_backoff_ = nullptr;
    bool accepting_ = false;
    std::shared_ptr<const detail::proxy_policy> proxy_policy_;
};

/// Bind immediately. Current-context form is for a running task/callback.
[[nodiscard]] inline listener listen(io_context& io, endpoint local, listen_options options = {})
{
    return {io, std::move(local), std::move(options)};
}

/// As above, on pace::this_context() at the call; throws std::logic_error when no context is running.
[[nodiscard]] inline listener listen(endpoint local, listen_options options = {})
{
    return listen(this_context(), std::move(local), std::move(options));
}

/// Sends one request and reads an exactly framed reply bounded by options.max_reply_size. Copies `request`
/// before returning, so the task does not borrow it.
task<std::vector<std::byte>> async_exchange(
    endpoint peer,
    std::span<const std::byte> request,
    std::size_t reply_size,
    client_options options = {}
);
/// The blocking form, on a fresh context within the `wait` budget (30 seconds by default).
[[nodiscard]] std::vector<std::byte> exchange(
    endpoint peer,
    std::span<const std::byte> request,
    std::size_t reply_size,
    blocking_options wait = {},
    client_options options = {}
);
} // namespace pace::tcp
