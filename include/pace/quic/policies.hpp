#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/crypto/primitives.hpp>
#include <pace/net/udp.hpp>
#include <pace/quic/congestion.hpp>
#include <pace/quic/qlog.hpp>

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace pace::quic
{
namespace detail
{
struct engine_access;
} // namespace detail

namespace cid
{
/// Issues random 12-byte connection IDs.
struct random
{
    [[nodiscard]] std::vector<std::byte> operator()() const
    {
        std::vector<std::byte> id(12);
        crypto::random_bytes(id);
        return id;
    }
};
} // namespace cid

namespace transform
{
/// Sends and receives datagrams unchanged.
struct identity
{
    [[nodiscard]] bool encode(std::vector<std::byte>&) const
    {
        return true;
    }

    [[nodiscard]] bool decode(std::vector<std::byte>&) const
    {
        return true;
    }
};
} // namespace transform

namespace io
{
/// The default packet I/O: a UDP socket the connection or listener binds and owns.
using udp_socket = udp::socket;

/// An application-owned UDP port. The application feeds complete datagrams to inject()
/// on the owning reactor. The send callback borrows the payload until its task completes. It is one socket: a
/// connection on it reports std::system_error(operation_not_supported) from add_path, rebind or migrate to another
/// local address, and listener_base::set_preferred_address throws std::logic_error.
struct injected
{
    using sender = std::function<task<std::size_t>(std::span<const std::byte>, udp::endpoint, udp::packet_info)>;
    /// The port's bound address; its port must not be 0.
    udp::endpoint local{};
    /// Sends one datagram and returns the bytes sent.
    sender send{};
    /// Whether `send` honours packet_info::ecn and whether the port sets don't-fragment (enabling path MTU probes).
    bool supports_ecn{}, dont_fragment{};

    /// Share a bound UDP socket with application sends on its owning context.
    [[nodiscard]] static injected share(udp::socket& socket)
    {
        auto local = socket.local_endpoint();
        udp::send_access::share(socket);
        return {std::move(local), shared_sender{&socket}};
    }

    [[nodiscard]] udp::endpoint local_endpoint() const
    {
        return local;
    }

    void close() noexcept
    {
    }

    /// Sends through `send`; a partial write throws std::system_error(io_error).
    task<std::size_t> send_to(std::span<const std::byte> data, udp::endpoint peer, udp::packet_info info = {})
    {
        const auto count = co_await send(data, std::move(peer), std::move(info));
        if (count != data.size())
        {
            throw std::system_error(std::make_error_code(std::errc::io_error), "partial UDP datagram write");
        }
        co_return count;
    }

private:
    friend struct detail::engine_access;

    struct shared_sender
    {
        udp::socket* socket;

        task<std::size_t> operator()(std::span<const std::byte> data, udp::endpoint peer, udp::packet_info info) const
        {
            return socket->send_to(data, std::move(peer), std::move(info));
        }
    };

    [[nodiscard]] udp::socket* shared_socket() const
    {
        const auto* shared = send.target<shared_sender>();
        return shared ? shared->socket : nullptr;
    }
};
} // namespace io

/// Satisfied when a policy set reads and writes datagrams through an application-owned port.
template <class Policies>
concept injected_io = std::is_same_v<typename Policies::packet_io, io::injected>;

namespace path
{
/// The default path policy. Derive from it to replace one hook and keep the others.
struct standard
{
    /// Whether to use a path from local address `local` to peer address `remote`. The transport still validates it.
    [[nodiscard]] bool accept(const udp::endpoint& local, const udp::endpoint& remote) const
    {
        (void)local;
        (void)remote;
        return true; // The transport authenticates packets and validates new paths.
    }

    /// Whether a new multipath path starts as a standby (backup) path.
    [[nodiscard]] bool initially_backup(
        std::uint32_t path_id,
        const udp::endpoint& local,
        const udp::endpoint& remote
    ) const
    {
        (void)path_id;
        (void)local;
        (void)remote;
        return false;
    }

    /// Whether to abandon a multipath path after `consecutive` probe timeouts without an acknowledgment.
    [[nodiscard]] bool abandon_after_pto(std::uint32_t path_id, unsigned consecutive) const
    {
        (void)path_id;
        return consecutive >= 3;
    }
};
} // namespace path

namespace sched
{
/// Candidates are validated paths with available CIDs. A zero ready_at means writable now.
struct path_candidate
{
    std::uint32_t id{};
    std::chrono::microseconds smoothed_rtt{};
    cc::clock::time_point ready_at{};
    bool backup{};
};

/// Prefers available paths over backups, then the earliest writable, then the lowest RTT.
struct min_rtt
{
    std::uint32_t operator()(std::span<const path_candidate> paths) const
    {
        return std::ranges::min_element(
                   paths,
                   {},
                   [](const auto& p) { return std::tuple(p.backup, p.ready_at, p.smoothed_rtt, p.id); }
        )->id;
    }
};

/// Sends on the lowest-numbered available path, and on backups only when no available path remains.
struct primary_backup
{
    std::uint32_t operator()(std::span<const path_candidate> paths) const
    {
        return std::ranges::min_element(paths, {}, [](const auto& p) { return std::pair(p.backup, p.id); })->id;
    }
};
} // namespace sched

namespace trace
{
/// Records nothing.
struct none
{
    void packet(bool, std::size_t) const
    {
    }
};
} // namespace trace

/// A multipath scheduler: returns the ID of one of the candidates (never empty) for the next packet.
template <class S>
concept path_scheduler = std::default_initializable<S> && requires(S& s, std::span<const sched::path_candidate> paths) {
    { s(paths) } -> std::convertible_to<std::uint32_t>;
};

/// A path policy with the three hooks of path::standard. Derive from path::standard to keep its defaults.
template <class P>
concept path_policy =
    std::default_initializable<P> && requires(P& p, const udp::endpoint& address, std::uint32_t id, unsigned count) {
        { p.accept(address, address) } -> std::convertible_to<bool>;
        { p.initially_backup(id, address, address) } -> std::convertible_to<bool>;
        { p.abandon_after_pto(id, count) } -> std::convertible_to<bool>;
    };

/// Rewrites every outgoing (encode) and incoming (decode) UDP payload in place; returning false drops it. Each socket
/// of a connection or listener holds its own copy.
template <class T>
concept datagram_transform = std::copy_constructible<T> && requires(T& t, std::vector<std::byte>& datagram) {
    { t.encode(datagram) } -> std::convertible_to<bool>;
    { t.decode(datagram) } -> std::convertible_to<bool>;
};

/// Returns a new connection ID of 1 to 20 bytes on each call. All IDs of one listener must have the same length.
template <class C>
concept connection_id_generator = std::copy_constructible<C> && requires(const C& c) {
    { c() } -> std::same_as<std::vector<std::byte>>;
};

/// Called synchronously for every datagram sent (`outgoing` true) or received, with its size in bytes.
template <class T>
concept packet_tracer =
    std::default_initializable<T> && requires(T& t, bool outgoing, std::size_t size) { t.packet(outgoing, size); };

/// What a connection reads and writes datagrams through: io::injected, or a socket type with the shape of
/// udp::socket (constructed from a context and a local endpoint, with receive_from, send_to, local_endpoint and close).
/// Optional, used when present: a constructor taking udp::bind_options (needed to bind a path to an interface), and
/// receive_from and send_to overloads taking udp::packet_info (ECN and source addresses). An io::injected port has
/// one local socket only, so calls that need another (add_path, rebind, migrate to a new local address) fail with
/// std::system_error(operation_not_supported).
template <class S>
concept datagram_port =
    std::same_as<S, io::injected>
    || requires(S& s, io_context& io, udp::endpoint to, std::span<std::byte> in, std::span<const std::byte> out) {
           S(io, to);
           { s.receive_from(in) } -> std::same_as<task<udp::datagram>>;
           { s.send_to(out, to) } -> std::same_as<task<std::size_t>>;
           { s.local_endpoint() } -> std::convertible_to<udp::endpoint>;
           s.close();
       };

/// A complete policy set, as basic_connection and basic_listener take it. Derive from default_policies and replace
/// the members you need.
template <class P>
concept policy_set = cc::controller<typename P::congestion_control> && datagram_transform<typename P::packet_transform>
                     && datagram_port<typename P::packet_io> && connection_id_generator<typename P::connection_id>
                     && path_policy<typename P::path_control> && path_scheduler<typename P::scheduler>
                     && packet_tracer<typename P::tracer>;

/// The default policies: CUBIC, unchanged datagrams over an owned UDP socket, random 12-byte connection IDs, every
/// path accepted, the lowest-RTT scheduler and no packet tracing.
struct default_policies
{
    using congestion_control = cc::cubic;
    using packet_transform = transform::identity;
    using packet_io = io::udp_socket;
    using connection_id = cid::random;
    using path_control = path::standard;
    using scheduler = sched::min_rtt;
    using tracer = trace::none;
};

namespace detail
{
// Checks a policy set with one readable message per member instead of a failed constraint.
template <class P>
consteval bool check_policies()
{
    static_assert(
        !requires { typename P::trace; },
        "QUIC policies: the member `trace` is now `tracer`; enable qlog with transport_options::qlog"
    );
    using controller = P::congestion_control;
    static_assert(
        cc::controller<controller>,
        "QUIC policies: congestion_control must satisfy quic::cc::controller (default-constructible, with "
        "on_packet_sent, on_ack, on_loss, on_persistent_congestion, congestion_window and pacing_rate)"
    );
    static_assert(
        !requires { &controller::on_ecn_ce; } || requires(controller& c, const cc::sample& e) { c.on_ecn_ce(e); },
        "QUIC policies: congestion_control::on_ecn_ce must take a const cc::sample&"
    );
    static_assert(
        !requires { &controller::reset_path; } || requires(controller& c) { c.reset_path(); },
        "QUIC policies: congestion_control::reset_path must take no arguments"
    );
    static_assert(
        !requires { &controller::state_name; } || requires(const controller& c, cc::clock::time_point sent) {
            { c.state_name(sent) } -> std::convertible_to<std::string_view>;
        },
        "QUIC policies: congestion_control::state_name must take a cc::clock::time_point and return a string_view"
    );
    static_assert(
        datagram_transform<typename P::packet_transform>,
        "QUIC policies: packet_transform must satisfy quic::datagram_transform (copyable, with bool "
        "encode(std::vector<std::byte>&) and bool decode(std::vector<std::byte>&))"
    );
    static_assert(
        datagram_port<typename P::packet_io>,
        "QUIC policies: packet_io must satisfy quic::datagram_port (io::injected or a udp::socket-like type)"
    );
    static_assert(
        connection_id_generator<typename P::connection_id>,
        "QUIC policies: connection_id must satisfy quic::connection_id_generator (copyable, const operator() "
        "returning std::vector<std::byte>)"
    );
    static_assert(
        path_policy<typename P::path_control>,
        "QUIC policies: path_control must satisfy quic::path_policy (accept, initially_backup and "
        "abandon_after_pto with the signatures of path::standard; derive from path::standard to keep defaults)"
    );
    static_assert(
        path_scheduler<typename P::scheduler>,
        "QUIC policies: scheduler must satisfy quic::path_scheduler (default-constructible, operator() taking "
        "std::span<const sched::path_candidate> and returning a path ID)"
    );
    static_assert(
        packet_tracer<typename P::tracer>,
        "QUIC policies: tracer must satisfy quic::packet_tracer (default-constructible, with packet(bool, "
        "std::size_t))"
    );
    return true;
}

// One binding per path and per socket keeps the state machine and TLS implementation out of application TUs.
struct path_binding
{
    std::shared_ptr<void> state;
    void* controller{};
    void (*sent)(void*, const cc::sample&);
    void (*ack)(void*, const cc::sample&);
    void (*loss)(void*, const cc::sample&);
    void (*ce)(void*, const cc::sample&);
    void (*persistent)(void*, const cc::sample&);
    std::uint64_t (*window)(void*);
    std::uint64_t (*rate)(void*);
    std::string_view (*congestion_state)(void*, cc::clock::time_point);
    bool (*reset_congestion)(void*);
    bool (*accept)(void*, const udp::endpoint&, const udp::endpoint&);
    bool (*initially_backup)(void*, std::uint32_t, const udp::endpoint&, const udp::endpoint&);
    bool (*abandon_after_pto)(void*, std::uint32_t, unsigned);
    std::uint32_t (*select)(void*, std::span<const sched::path_candidate>);
    std::string_view policy_name;
};

struct socket_output;

struct socket_binding
{
    std::shared_ptr<void> state{};
    udp::endpoint (*local)(void*){};
    void (*close)(void*){};
    task<udp::datagram> (*receive)(void*, std::span<std::byte>, udp::packet_info&){};
    /// Sends one datagram; `source`, when set, names the local address a wildcard-bound socket replies from.
    task<std::size_t> (*send)(
        void*,
        std::span<const std::byte>,
        udp::endpoint,
        bool,
        const udp::packet_info*,
        udp::send_access::check
    ){};
    bool (*encode)(void*, std::vector<std::byte>&){};
    bool (*decode)(void*, std::vector<std::byte>&){};
    std::vector<std::byte> (*cid)(void*){};
    bool can_probe_mtu{};
    bool (*can_mark)(void*){};
    udp::socket* native_udp = nullptr;
    std::shared_ptr<socket_output> output{};
};

struct policy_factory
{
    path_binding (*path)();
    std::function<socket_binding(io_context&, udp::endpoint, unsigned)> make_socket;

    socket_binding socket(io_context& io, udp::endpoint local, unsigned interface_index = 0);
};
} // namespace detail
} // namespace pace::quic
#endif
