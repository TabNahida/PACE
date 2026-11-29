#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/net/buffer.hpp>
#ifdef PACE_HAS_NATIVE_TLS
#include <pace/tls/handshake.hpp>
#endif
#include <pace/net/stream_io.hpp>
#include <pace/net/udp.hpp>

#include <chrono>
#include <memory>
#include <optional>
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

#include <pace/quic/detail/handles.inc>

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
