#pragma once

#include <pace/net/buffer.hpp>
#include <pace/net/client_options.hpp>
#include <pace/net/ip.hpp>
#include <pace/net/socket_options.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/platform.hpp>
#include <pace/runtime/task.hpp>
#include <pace/runtime/this_context.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::detail
{
class reactor_signal;
} // namespace pace::detail

namespace pace::udp
{
/// A UDP address with the same rules as tcp::endpoint: numeric, unbracketed IPv4/IPv6 and a port.
/// Invalid input, including %zone suffixes, throws std::invalid_argument when the endpoint is used.
struct endpoint
{
    /// Numeric IPv4 or IPv6 address.
    std::string address = "127.0.0.1";
    /// Port; 0 when binding picks a free port.
    std::uint16_t port = 0;
    /// Must match `address` unless unspecified; inspection reports the concrete family.
    address_family family = address_family::unspecified;
    /// IPv6 interface index; must be 0 for IPv4.
    std::uint32_t scope_id = 0;
};

/// Options for binding a socket.
struct bind_options
{
    /// Sets IPV6_V6ONLY on an IPv6 endpoint. Set false for explicit dual-stack; must stay true on IPv4.
    bool ipv6_only = true;
    /// Enable destination address and ECN reception before binding.
    bool packet_info = false;
    /// Enable Linux GRO or Windows URO. Read via the packet_info overload to obtain segment_size.
    bool coalesce = false;
    /// Native options applied before binding: interface_index, mark, routing_table, dont_fragment (kept across
    /// automatic family selection) and transparent (Linux transparent bind with original-destination control
    /// messages). The TCP-only fields throw std::invalid_argument.
    socket_options socket{};
};

/// Per-datagram control information. A missing address, zero interface or absent ECN lets the OS choose on send.
struct packet_info
{
    std::string local_address{};
    unsigned interface_index = 0;
    std::optional<unsigned> ecn{};
    /// GSO/USO segment size on send, GRO/URO segment size on receive (zero for an ordinary datagram).
    std::uint16_t segment_size = 0;
    /// Original destination supplied by Linux transparent reception, including its port.
    std::optional<endpoint> original_destination{};
};

/// Result of receive_from().
struct datagram
{
    /// Bytes copied; a zero-length datagram is not EOF.
    std::size_t size = 0;
    /// Source address and port.
    endpoint sender{};
    /// The datagram was larger than the buffer; its remainder was discarded.
    bool truncated = false;
};

/// One borrowed payload and its destination for send_batch().
struct outgoing_datagram
{
    std::span<const std::byte> bytes{};
    endpoint destination{};
};

/// One caller-owned receive buffer and its result for receive_batch().
struct incoming_datagram
{
    std::span<std::byte> buffer{};
    datagram received{};
};

/// Owns the received bytes. An empty `data` is a valid datagram, not EOF.
struct packet
{
    /// The received bytes.
    std::vector<std::byte> data{};
    /// Source address and port.
    endpoint sender{};
    /// The datagram was larger than the capacity; its remainder was discarded.
    bool truncated = false;
};

class socket;

/// Implementation support for the native QUIC writer; not part of the API.
struct send_access
{
    /// A submission check run before each send.
    struct check
    {
        static constexpr auto rejected = std::numeric_limits<std::size_t>::max();

        bool (*valid)(const void*) = nullptr;
        const void* state = nullptr;
        void (*defer)(const void*) = nullptr;

        [[nodiscard]] bool allowed() const
        {
            return !valid || valid(state);
        }
    };

    static void share(socket&);
    static task<std::size_t> send(socket&, std::span<const std::byte>, endpoint, const packet_info*, check);
};

/// Numeric IPv4/IPv6, move-only, context-affine. One send and one receive may be
/// outstanding; a second operation in one direction throws std::logic_error. Keep the object and borrowed
/// buffers alive until completion. Move only while idle. Close on the owning loop (or outside run()), then allow
/// cancelled operations to unwind before destroying the object. Context outlives it.
class socket
{
public:
    /// Unbound socket; starts as IPv4 and switches to IPv6 on the first IPv6 bind or send_to.
    explicit socket(io_context& context);
    /// Unbound socket of a fixed family that rejects addresses of the other family.
    socket(io_context& context, address_family family);
    /// Creates a socket and binds it to `local`.
    socket(io_context& context, endpoint local, bind_options options = {});
    /// Takes ownership of an idle IPv4/IPv6 UDP socket on success. On failure the caller owns fd.
    [[nodiscard]] static socket adopt(io_context& context, native_socket_type fd);
    /// Closes the socket.
    ~socket();
    /// Moves the handle; only while idle. Move assignment closes the destination's previous socket first.
    socket(socket&& other) noexcept;
    socket& operator=(socket&& other) noexcept;
    socket(const socket&) = delete;
    socket& operator=(const socket&) = delete;

    /// Binds an idle socket (std::logic_error while an operation is outstanding). Synchronous; may run before run().
    /// Dual-stack interface_index applies to both families, including zero. Failure applying the second
    /// binding closes the socket and propagates the system error.
    void bind(endpoint local, bind_options options = {});
    /// The bound address and port. Throws std::system_error.
    [[nodiscard]] endpoint local_endpoint() const;
    /// Sets or clears SO_BROADCAST. IPv4 only: IPv6 throws std::system_error(operation_not_supported).
    void set_broadcast(bool enabled = true);
    /// Set the fragmentation policy, retaining it across automatic address-family selection.
    void set_dont_fragment(bool enabled = true);
    /// Sends one datagram and returns its size; `bytes` stay borrowed until completion. More than 65,507 bytes,
    /// or a partial send, throws std::system_error(message_size).
    task<std::size_t> send_to(std::span<const std::byte> bytes, endpoint destination);
    task<result<std::size_t>> send_to(as_result_t, std::span<const std::byte> bytes, endpoint destination);
    /// Receives one datagram into `buffer`, which must not be empty (std::invalid_argument).
    task<datagram> receive_from(std::span<std::byte> buffer);
    task<result<datagram>> receive_from(as_result_t, std::span<std::byte> buffer);

    /// Send with a source address, interface and/or ECN codepoint (0..3).
    task<std::size_t> send_to(std::span<const std::byte> bytes, endpoint destination, packet_info info);
    task<result<std::size_t>> send_to(
        as_result_t,
        std::span<const std::byte> bytes,
        endpoint destination,
        packet_info info
    );
    /// Receives the available ancillary information; enable bind_options::packet_info before packets arrive.
    task<datagram> receive_from(std::span<std::byte> buffer, packet_info& info);
    task<result<datagram>> receive_from(as_result_t, std::span<std::byte> buffer, packet_info& info);

    /// Sends a prefix of up to 32 messages of one address family. Returns after the first successful batch.
    task<std::size_t> send_batch(std::span<const outgoing_datagram> messages);
    /// Waits for one datagram and drains up to 32 into the supplied slots. Only the returned prefix is valid.
    task<std::size_t> receive_batch(std::span<incoming_datagram> messages);

    /// Owned datagrams for small applications. receive() allocates up to 64 KiB;
    /// use receive_from(span) to reuse storage or control larger datagrams.
    /// send() copies `bytes` before returning, so they need not outlive the call, and otherwise behaves like
    /// send_to().
    task<std::size_t> send(std::span<const std::byte> bytes, endpoint destination);

    /// Receives one datagram into an owned packet of at most `capacity` bytes. Throws std::invalid_argument for 0
    /// and std::length_error above 65536, before any I/O.
    task<packet> receive(std::size_t capacity = 65536);

    /// Idempotent. Cancels pending waits and closes the handle; keep the object alive until they unwind.
    void close() noexcept;

    /// Whether the socket owns a handle.
    [[nodiscard]] bool is_open() const noexcept
    {
        return fd_ != invalid_socket;
    }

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

private:
    friend struct batch_access;
    friend struct owned_receive;
    friend struct send_access;
    friend struct send_test_access;
    socket(io_context& context, native_socket_type fd, address_family family, bool ipv6_only) noexcept;
    template <bool with_result>
    task<result_access::value<with_result, std::size_t>> send_impl(
        std::span<const std::byte> bytes,
        endpoint destination,
        const packet_info* info,
        send_access::check check = {}
    );
    template <bool with_result, class Buffer>
    task<result_access::value<with_result, datagram>> receive_impl(Buffer storage, packet_info* info);
    task<std::error_code> wait_for_send();
    void select_family(address_family family);
    io_context* context_;
    native_socket_type fd_ = invalid_socket;
    bool adopted_ = false;
    bool sending_ = false, receiving_ = false;
    std::unique_ptr<pace::detail::reactor_signal> senders_;
    bool coalescing_ = false;
    bool prefetch_reads_ = false;
    std::optional<bool> dont_fragment_;
    address_family family_ = address_family::ipv4;
    bool automatic_family_ = true, family_selected_ = false, ipv6_only_ = true;
};

/// An unbound socket on `io`. `unspecified` starts as IPv4 and switches on the first IPv6 bind or send_to;
/// a fixed family rejects addresses of the other family.
[[nodiscard]] inline socket open(io_context& io, address_family family = address_family::unspecified)
{
    return {io, family};
}

/// As above, on pace::this_context() at the call; throws std::logic_error when no context is running.
[[nodiscard]] inline socket open(address_family family = address_family::unspecified)
{
    return open(this_context(), family);
}

/// A socket bound to `local`; port 0 picks a free port.
[[nodiscard]] inline socket bind(io_context& io, endpoint local, bind_options options = {})
{
    return {io, std::move(local), options};
}

/// As above, on pace::this_context() at the call; throws std::logic_error when no context is running.
[[nodiscard]] inline socket bind(endpoint local, bind_options options = {})
{
    return bind(this_context(), std::move(local), options);
}

/// Sends one datagram and accepts the first reply from the same numeric endpoint.
/// options.max_reply_size is the receive capacity (1..65536); oversized replies report truncation.
/// Copies `request` before returning, so the task does not borrow it.
task<packet> async_exchange(endpoint peer, std::span<const std::byte> request, client_options options = {});
/// The blocking form, on a fresh context within the `wait` budget (30 seconds by default).
[[nodiscard]] packet exchange(
    endpoint peer,
    std::span<const std::byte> request,
    blocking_options wait = {},
    client_options options = {}
);
/// Blocking send on a fresh socket within the `wait` budget. Reports the number of bytes accepted locally.
std::size_t send(
    endpoint peer,
    std::span<const std::byte> message,
    blocking_options wait = {},
    client_options options = {}
);
} // namespace pace::udp
