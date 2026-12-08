#pragma once

#include <pace/quic/connection.hpp>
#include <pace/runtime/channel.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// What HTTP/3 does for WebTransport (draft-ietf-webtrans-http3-17): it advertises the setting, recognises the
// WebTransport streams the peer opens and hands them to the session they name, and opens streams for a session.
// The session itself lives in the webtransport module.
namespace pace::http3::webtransport_wire
{
// The signal value that starts a bidirectional WebTransport stream (also the WT_STREAM frame type).
inline constexpr std::uint64_t stream_signal = 0x41;
// The unidirectional stream type of a WebTransport stream.
inline constexpr std::uint64_t uni_stream_type = 0x54;
// SETTINGS_WT_ENABLED of draft 17, and of drafts 15 and 16, whose wire format is the same (section 7.1).
inline constexpr std::uint64_t enabled_setting = 0x20b8933b;
inline constexpr std::uint64_t enabled_setting_draft16 = 0x2c7cf000;
// Error codes.
inline constexpr std::uint64_t buffered_stream_rejected = 0x3994bd84;
inline constexpr std::uint64_t session_gone = 0x170d7b68;
inline constexpr std::uint64_t flow_control_error = 0x045d4487;
inline constexpr std::uint64_t alpn_error = 0x0817b3dd;
inline constexpr std::uint64_t requirements_not_met = 0x212c0d48;
// Peer-opened streams of one session waiting for the application, and streams of sessions whose CONNECT has not
// been seen yet, per connection.
inline constexpr std::size_t stream_backlog = 64;
inline constexpr std::size_t early_stream_limit = 16;

// The capsules a session reads from its CONNECT stream: DATAGRAM, WT_CLOSE_SESSION, WT_DRAIN_SESSION and the
// flow-control capsules (sections 5 and 6).
inline bool session_capsule(std::uint64_t type) noexcept
{
    return type == 0 || type == 0x2843 || type == 0x78ae || (type >= 0x190b4d3d && type <= 0x190b4d44);
}

// The upgrade token of draft 15 and later, and the one of the earlier drafts that servers still accept.
inline bool is_protocol(std::string_view token) noexcept
{
    return token == "webtransport-h3" || token == "webtransport";
}
} // namespace pace::http3::webtransport_wire

namespace pace::http3::detail
{
// One WebTransport session as its HTTP/3 connection sees it, shared with the session object. Everything runs on the
// connection's context. The connection fills the operations and clears them (detach) when it ends.
struct webtransport_bridge
{
    struct arrival
    {
        quic::stream stream;
        // Stream bytes the connection read after the stream header, and whether they ended the stream.
        std::string prefix;
        bool fin = false;
    };

    webtransport_bridge(io_context& io, std::uint64_t id)
        : session(id)
        , signal(io, 1)
    {
    }

    webtransport_bridge(const webtransport_bridge&) = delete;
    webtransport_bridge& operator=(const webtransport_bridge&) = delete;

    ~webtransport_bridge()
    {
        close();
    }

    std::uint64_t session;
    // Peer-opened streams that the application has not accepted yet; before establishment they are buffered.
    std::deque<arrival> pending;
    channel<bool> signal;
    bool established = false, closed = false, draining = false;
    // The peer sent STOP_SENDING on the CONNECT stream: nothing more is written to it.
    bool output_stopped = false;
    // The peer advertised reset_stream_at, so streams are reset with RESET_STREAM_AT (draft 17 section 4.4).
    bool reliable_reset = false;
    // Opens a stream on the connection without waiting; empty while the peer's stream limit is reached.
    std::function<std::optional<quic::stream>(quic::stream_type)> try_open;
    // Waits for transport progress on the connection.
    std::function<task<void>()> wait_events;
    // Called once when the peer sends STOP_SENDING on the CONNECT stream (the session's end, draft 17 section 6).
    std::function<void()> on_output_stopped;

    [[nodiscard]] bool attached() const noexcept
    {
        return static_cast<bool>(try_open);
    }

    static void reject(quic::stream& stream, std::uint64_t code) noexcept
    {
        stream.reset(code);
    }

    // A stream the peer opened for this session.
    void offer(arrival incoming)
    {
        if (closed)
        {
            reject(incoming.stream, webtransport_wire::session_gone);
            return;
        }
        if (pending.size() >= webtransport_wire::stream_backlog)
        {
            reject(incoming.stream, webtransport_wire::buffered_stream_rejected);
            return;
        }
        pending.push_back(std::move(incoming));
        if (established)
        {
            (void)signal.try_send(true);
        }
    }

    void establish()
    {
        established = true;
        if (!pending.empty())
        {
            (void)signal.try_send(true);
        }
    }

    // The connection is going away (GOAWAY sent or received).
    void drain() noexcept
    {
        draining = true;
    }

    // The peer stopped reading the CONNECT stream: nothing more is written to it, and the session ends.
    void stop_output()
    {
        if (!std::exchange(output_stopped, true) && on_output_stopped)
        {
            on_output_stopped();
        }
    }

    // The session ended: no stream is accepted for it any more.
    void close() noexcept
    {
        closed = true;
        for (auto& waiting : pending)
        {
            reject(waiting.stream, webtransport_wire::session_gone);
        }
        pending.clear();
        signal.close();
    }

    // The connection ended.
    void detach() noexcept
    {
        try_open = {};
        wait_events = {};
        on_output_stopped = {};
        close();
    }
};
} // namespace pace::http3::detail
