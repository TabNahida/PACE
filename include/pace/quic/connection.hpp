#pragma once
#ifdef PACE_HAS_QUIC
#ifdef PACE_QUIC_NATIVE
#include <pace/quic/policies.hpp>
#endif
#include <pace/net/buffer.hpp>
#ifdef PACE_HAS_NATIVE_TLS
#include <pace/tls/handshake.hpp>
#endif
#include <pace/net/stream_io.hpp>
#include <pace/net/udp.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pace::quic
{
/// Library-internal access to a connection's transport; not for application use.
struct quic_driver;
} // namespace pace::quic

namespace pace::quic
{
/// Which side of a handshake a `quic::context` configures.
enum class role
{
    client,
    server
};

/// Direction of a stream opened with `connection::open_stream()`.
enum class stream_type
{
    bidirectional,
    unidirectional
};

#ifdef PACE_QUIC_NATIVE
enum class ecn_state
{
    idle,
    testing,
    unknown,
    capable,
    failed
};

/// Snapshot of a single validated sending path.
struct path_statistics
{
    std::uint32_t path_id;
    std::chrono::microseconds smoothed_rtt, min_rtt, latest_rtt;
    /// Window and flight size in bytes, pacing rate in bytes per second.
    std::uint64_t congestion_window, bytes_in_flight, pacing_rate;
    /// Maximum UDP payload size in bytes.
    std::size_t path_mtu;
    ecn_state ecn;
    /// Cumulative protected QUIC traffic on this path ID, including probes and retransmissions.
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    /// Standby status advertised by this endpoint and by its peer, respectively.
    bool local_backup{}, peer_backup{};
};

struct transport_statistics
{
    std::chrono::microseconds smoothed_rtt, min_rtt, latest_rtt;
    std::uint64_t congestion_window, bytes_in_flight, pacing_rate;
    std::uint64_t packets_sent, packets_received, packets_lost, bytes_sent, bytes_received;
    /// Current maximum UDP payload in bytes on the active path.
    std::size_t path_mtu;
};

namespace native
{
struct quic_driver;
#include <pace/quic/detail/handles.inc>
} // namespace native

using native::context;
using native::stream;

template <class Policies = default_policies>
class basic_connection : public native::connection
{
    friend struct engine_access;
    explicit basic_connection(native::connection connection);

public:
    basic_connection(io_context&, const quic::context&);
    basic_connection(io_context&, const quic::context&, typename Policies::packet_transform);
    basic_connection(io_context&, const quic::context&, io::injected)
    requires std::is_same_v<typename Policies::packet_io, io::injected>;
    basic_connection(io_context&, const quic::context&, io::injected, typename Policies::packet_transform)
    requires std::is_same_v<typename Policies::packet_io, io::injected>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
    requires std::is_same_v<typename Policies::packet_io, io::injected>
    {
        receive_external(payload, std::move(peer), info);
    }

    basic_connection(io_context& io, const tls::config& config)
        : basic_connection(io, quic::context(role::client, config))
    {
    }

    Policies::congestion_control& congestion();
};

template <class Policies = default_policies>
class basic_endpoint : public native::listener
{
public:
    basic_endpoint(io_context&, udp::endpoint, const quic::context&);
    basic_endpoint(io_context&, const quic::context&, io::injected)
    requires std::is_same_v<typename Policies::packet_io, io::injected>;
    basic_endpoint(io_context&, const quic::context&, io::injected, typename Policies::packet_transform)
    requires std::is_same_v<typename Policies::packet_io, io::injected>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
    requires std::is_same_v<typename Policies::packet_io, io::injected>
    {
        receive_external(payload, std::move(peer), info);
    }

    basic_endpoint(io_context&, udp::endpoint, const quic::context&, typename Policies::connection_id issuer);
    basic_endpoint(
        io_context&,
        udp::endpoint,
        const quic::context&,
        typename Policies::connection_id issuer,
        typename Policies::packet_transform
    );

    basic_endpoint(io_context& io, udp::endpoint local, const tls::config& config)
        : basic_endpoint(io, std::move(local), quic::context(role::server, config))
    {
    }

    task<basic_connection<Policies>> accept(std::chrono::milliseconds timeout = std::chrono::seconds(10));
};
extern template class basic_connection<default_policies>;
extern template class basic_endpoint<default_policies>;
using connection = basic_connection<>;
using listener = basic_endpoint<>;
#else
#include <pace/quic/detail/handles.inc>
#endif

/// Binds a listener on `io`; same as the listener constructor.
inline listener listen(io_context& io, udp::endpoint local, const quic::context& configuration)
{
    return {io, std::move(local), configuration};
}

/// Binds a listener on the current context. Must be called inside a running io_context.
inline listener listen(udp::endpoint local, const quic::context& configuration)
{
    return listen(this_context(), std::move(local), configuration);
}

/// Creates a client connection on `io` and completes connection::connect(). The task holds a copy of
/// `configuration`, so the caller's object need not outlive it.
inline task<connection> connect(
    io_context& io,
    quic::context configuration,
    udp::endpoint peer,
    std::string expected_name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)
)
{
    connection result(io, configuration);
    co_await result.connect(std::move(peer), std::move(expected_name), timeout);
    co_return result;
}

/// Same as connect(io_context&, ...) on the current context.
inline task<connection> connect(
    quic::context configuration,
    udp::endpoint peer,
    std::string expected_name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)
)
{
    co_return co_await connect(
        this_context(),
        std::move(configuration),
        std::move(peer),
        std::move(expected_name),
        timeout
    );
}
#ifdef PACE_HAS_NATIVE_TLS
inline listener listen(io_context& io, udp::endpoint local, const tls::config& settings)
{
    return {io, std::move(local), settings};
}

inline listener listen(udp::endpoint local, const tls::config& settings)
{
    return listen(this_context(), std::move(local), settings);
}

inline task<connection> connect(
    io_context& io,
    const tls::config& settings,
    udp::endpoint peer,
    std::string name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)
)
{
    return connect(io, quic::context(role::client, settings), std::move(peer), std::move(name), timeout);
}

inline task<connection> connect(
    const tls::config& settings,
    udp::endpoint peer,
    std::string name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)
)
{
    return connect(this_context(), settings, std::move(peer), std::move(name), timeout);
}
#endif
} // namespace pace::quic
#endif
