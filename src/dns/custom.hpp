#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/runtime/cancellation.hpp>
#include <pace/runtime/io_context.hpp>
#include "dns/wire.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace pace::dns
{
/// Runs `close` when the token is cancelled or its deadline passes, for application streams and datagram paths that
/// need not observe task cancellation. Unregisters on destruction.
class close_on_cancel
{
public:
    close_on_cancel(io_context& io, const cancellation_token& token, unique_function<void()> close);
    close_on_cancel(const close_on_cancel&) = delete;
    close_on_cancel& operator=(const close_on_cancel&) = delete;
    ~close_on_cancel() = default;

private:
    io_context::cancellation_handle cancelled_;
    io_context::timer_handle expired_;
};

/// Calls close() on scope exit: an application's handle may release its session only then, not on destruction.
template <class Handle>
class close_at_exit
{
public:
    explicit close_at_exit(Handle& handle) noexcept
        : handle_(&handle)
    {
    }

    close_at_exit(const close_at_exit&) = delete;
    close_at_exit& operator=(const close_at_exit&) = delete;

    ~close_at_exit()
    {
        handle_->close();
    }

private:
    Handle* handle_;
};

/// Closes and drops an optional handle.
template <class Handle>
void release(std::optional<Handle>& handle) noexcept
{
    if (handle)
    {
        handle->close();
        handle.reset();
    }
}

inline udp::endpoint datagram_peer(const tcp::endpoint& server)
{
    return {server.address, server.port, server.family, server.scope_id};
}

/// Whether a datagram came from `peer`, compared as udp_query does.
inline bool same_peer(const udp::endpoint& sender, const udp::endpoint& peer) noexcept
{
    return sender.address == peer.address && sender.port == peer.port && sender.scope_id == peer.scope_id;
}

/// One UDP query through via.open_datagram.
task<wire::message> custom_udp_query(
    const custom_transport& via,
    const tcp::endpoint& server,
    const wire::question& q,
    bool strict
);

/// DNS over TCP through via.open_stream: each query borrows a whole stream, and one idle stream per server is kept
/// for reuse until the idle timeout. Never overlaps a read and a write, so any stream will do.
class custom_streams
{
public:
    custom_streams() = default;
    custom_streams(const custom_streams&) = delete;
    custom_streams& operator=(const custom_streams&) = delete;
    ~custom_streams();

    task<wire::message> exchange(
        const custom_transport& via,
        const tcp::endpoint& server,
        const wire::question& question,
        bool strict,
        std::chrono::milliseconds idle_timeout
    );

private:
    struct idle_stream
    {
        std::optional<any_stream> stream;
        io_context::timer_handle expiry;
    };

    // Keeps `stream` as the server's idle stream unless one is already kept.
    void keep(const std::string& key, any_stream stream, std::chrono::milliseconds idle_timeout);

    std::map<std::string, std::shared_ptr<idle_stream>> idle_;
};
} // namespace pace::dns
