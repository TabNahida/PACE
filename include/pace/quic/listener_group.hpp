#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/quic/connection.hpp>
#include <pace/runtime/runtime.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pace::quic
{
/// How a listener group brings each datagram to the worker whose connection it belongs to.
enum class worker_routing
{
    /// Linux: an eBPF program attached to the group's SO_REUSEPORT sockets picks the owning worker's socket from the
    /// destination connection ID. A datagram it cannot place is still forwarded in the process.
    kernel,
    /// The worker that receives a datagram hands it to the owning worker in the process.
    forwarding
};

/// Options of a listener group. Set the fields with designated initializers.
struct listener_group_options
{
    /// Linux: load the eBPF program that steers datagrams to their worker's socket in the kernel. Loading needs
    /// CAP_BPF (Linux 5.8 and later) or CAP_SYS_ADMIN; when it fails, or with false, datagrams are forwarded in the
    /// process and routing_diagnostic() says why.
    bool kernel_routing = true;
    /// Bind one UDP socket, on the first worker, that receives the datagrams of every worker and sends theirs. Always
    /// the case where SO_REUSEPORT does not exist (Windows). When the first worker's listener closes before the
    /// others, the socket stays open for them until the last one closes.
    bool single_socket = false;
    /// On Linux with kernel routing, prefer a worker with fewer connections for new client Initials.
    /// The first flight may be forwarded in the process. Established connections never move.
    bool balance_initial = false;
};

/// The policy-independent part of a listener group: one UDP port served by the workers of a runtime. Every
/// basic_listener_group<Policies> derives from it. Not copyable or movable.
class listener_group_base
{
public:
    ~listener_group_base();
    listener_group_base(const listener_group_base&) = delete;
    listener_group_base& operator=(const listener_group_base&) = delete;

    /// The number of workers, one listener each. Thread-safe.
    [[nodiscard]] std::size_t size() const noexcept;
    /// The bound address, with the port the system chose for port 0. Thread-safe.
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// How datagrams reach their worker. Thread-safe.
    [[nodiscard]] worker_routing routing() const noexcept;
    /// Why the kernel does not route the datagrams (the eBPF program could not be loaded, it was not requested, the
    /// platform has none), or empty when it does. Thread-safe.
    [[nodiscard]] std::string routing_diagnostic() const;
    /// The datagrams one worker received and handed to another since construction. Thread-safe.
    [[nodiscard]] std::uint64_t forwarded_datagrams() const noexcept;
    /// The datagrams lost between workers since construction: a worker's forwarding queue was full, or a worker's
    /// packet found the first worker's socket closed. Thread-safe.
    [[nodiscard]] std::uint64_t dropped_datagrams() const noexcept;

private:
    template <class>
    friend class basic_listener_group;
    friend struct detail::listener_group_access;
    listener_group_base(std::size_t workers, const listener_group_options& options, bool quic_lb);
    [[nodiscard]] detail::group_socket socket_mode(std::size_t index) const noexcept;
    [[nodiscard]] detail::group_member member(std::size_t index) const;
    // Before the workers share `local` with SO_REUSEPORT: binds it once without, so that a port another socket holds
    // fails with address_in_use, and returns the bound address.
    [[nodiscard]] udp::endpoint reserve(io_context& io, udp::endpoint local) const;
    void start();
    std::shared_ptr<detail::worker_group> state_;
};

/// One UDP port served by every worker of a runtime: worker i accepts the connections of the listener `group[i]` on
/// `workers.context(i)`. Each worker issues connection IDs that name it, and each datagram is brought to the worker
/// that owns its connection, also after the client's address changes (NAT rebinding, migration, a new multipath
/// path). Where SO_REUSEPORT exists each worker binds its own socket to the port and sends from it; elsewhere the
/// first worker's socket receives and sends for all. The workers share the keys of Retry and NEW_TOKEN tokens and of
/// stateless resets. `Policies::packet_io` must be `io::udp_socket`. Custom policy sets need
/// <pace/quic/custom_policies.hpp>.
template <class Policies = default_policies>
class basic_listener_group : public listener_group_base
{
    static_assert(detail::check_policies<Policies>());

public:
    /// Binds `local` on every worker of `workers` and starts receiving. Construct and destroy the group, which closes
    /// every listener, while the runtime is not running. Copies both configurations. Throws std::invalid_argument for
    /// more than 256 workers and for connection IDs longer than 19 bytes, std::system_error when a bind fails.
    basic_listener_group(
        runtime& workers,
        udp::endpoint local,
        const tls::config& config,
        const transport_options& options = {},
        const listener_group_options& group = {}
    );
    /// As above, with a connection ID issuer that every worker copies, a cid::quic_lb one for example.
    basic_listener_group(
        runtime& workers,
        udp::endpoint local,
        const tls::config& config,
        detail::connection_id_of<Policies>::type issuer,
        const transport_options& options = {},
        const listener_group_options& group = {}
    );
    /// The listener of worker `worker`. Use it only on that worker's context. Throws std::out_of_range for
    /// worker >= size().
    [[nodiscard]] basic_listener<Policies>& operator[](std::size_t worker);

private:
    template <class MakeCid>
    void open(
        runtime& workers,
        udp::endpoint local,
        const tls::config& config,
        MakeCid make_cid,
        const transport_options& options
    );
    std::vector<std::unique_ptr<basic_listener<Policies>>> listeners_;
};
extern template class basic_listener_group<default_policies>;
using listener_group = basic_listener_group<>;
} // namespace pace::quic
#endif
