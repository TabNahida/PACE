#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/crypto/primitives.hpp>
#include <pace/net/udp.hpp>
#include <pace/quic/congestion.hpp>
#include <pace/quic/qlog.hpp>

#include <algorithm>
#include <chrono>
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
struct engine_access;

namespace cid
{
struct random
{
    std::vector<std::byte> operator()() const
    {
        std::vector<std::byte> id(12);
        crypto::random_bytes(id);
        return id;
    }
};
} // namespace cid

namespace transform
{
struct identity
{
    bool encode(std::vector<std::byte>&) const
    {
        return true;
    }

    bool decode(std::vector<std::byte>&) const
    {
        return true;
    }
};
} // namespace transform

namespace io
{
using udp_socket = udp::socket;

/// An application-owned UDP port. The application feeds complete datagrams to inject()
/// on the owning reactor. The send callback borrows the payload until its task completes.
struct injected
{
    using sender = std::function<task<std::size_t>(std::span<const std::byte>, udp::endpoint, udp::packet_info)>;
    udp::endpoint local;
    sender send;
    bool supports_ecn{}, dont_fragment{};

    /// Share a bound UDP socket with application sends on its owning context.
    static injected share(udp::socket& socket)
    {
        auto local = socket.local_endpoint();
        udp::send_access::share(socket);
        return {std::move(local), shared_sender{&socket}};
    }

    udp::endpoint local_endpoint() const
    {
        return local;
    }

    void close() noexcept
    {
    }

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
    friend struct quic::engine_access;

    struct shared_sender
    {
        udp::socket* socket;

        task<std::size_t> operator()(std::span<const std::byte> data, udp::endpoint peer, udp::packet_info info) const
        {
            return socket->send_to(data, std::move(peer), std::move(info));
        }
    };

    udp::socket* shared_socket() const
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
struct standard
{
    bool accept(const udp::endpoint&, const udp::endpoint&) const
    {
        return true; // The transport authenticates packets and validates new paths.
    }

    bool initially_backup(std::uint32_t, const udp::endpoint&, const udp::endpoint&) const
    {
        return false;
    }

    bool abandon_after_pto(std::uint32_t, unsigned consecutive) const
    {
        return consecutive >= 3;
    }
};
} // namespace path

namespace sched
{
/// Candidates are validated paths with available CIDs. A zero ready_at means writable now.
struct path_candidate
{
    std::uint32_t id;
    std::chrono::microseconds smoothed_rtt;
    cc::clock::time_point ready_at;
    bool backup;
};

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

    udp::endpoint operator()(const udp::endpoint& single_path) const
    {
        return single_path;
    }
};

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
struct none
{
    void packet(bool, std::size_t) const
    {
    }
};
} // namespace trace

struct default_policies
{
    using congestion_control = cc::cubic;
    using packet_transform = transform::identity;
    using packet_io = io::udp_socket;
    using connection_id = cid::random;
    using path_control = path::standard;
    using scheduler = sched::min_rtt;
    using trace = trace::none;
};

namespace native
{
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
    udp::endpoint (*destination)(void*, const udp::endpoint&);
};

struct socket_output;

struct socket_binding
{
    std::shared_ptr<void> state;
    udp::endpoint (*local)(void*);
    void (*close)(void*);
    task<udp::datagram> (*receive)(void*, std::span<std::byte>, udp::packet_info&);
    /// Sends one datagram; `source`, when set, names the local address a wildcard-bound socket replies from.
    task<std::size_t> (*send)(
        void*,
        std::span<const std::byte>,
        udp::endpoint,
        bool,
        const udp::packet_info*,
        udp::send_access::check
    );
    bool (*encode)(void*, std::vector<std::byte>&);
    bool (*decode)(void*, std::vector<std::byte>&);
    std::vector<std::byte> (*cid)(void*);
    bool can_probe_mtu{};
    bool (*can_mark)(void*);
    udp::socket* native_udp = nullptr;
    std::shared_ptr<socket_output> output{};
};

struct policy_factory
{
    bool qlog_enabled;
    path_binding (*path)();
    std::function<socket_binding(io_context&, udp::endpoint, unsigned)> make_socket;

    socket_binding socket(io_context& io, udp::endpoint local, unsigned interface_index = 0);
};
} // namespace native
} // namespace pace::quic
#endif
