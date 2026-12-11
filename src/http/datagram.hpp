#pragma once

#include <pace/http/datagram.hpp>
#include <pace/runtime/channel.hpp>
#include "http/capsule.hpp"

namespace pace::http
{
struct detail::datagram_inbox
{
    explicit datagram_inbox(io_context& io)
        : incoming(io, 16)
    {
    }

    capsule_parser parser;
    std::exception_ptr failure;
    channel<std::vector<std::byte>> incoming;
    std::function<void()> on_accept;
    // Capsules other than DATAGRAM that the parser was told to collect (datagram_access::observe). Throwing
    // capsule_error fails the tunnel as a malformed capsule does.
    std::function<void(std::uint64_t, std::string)> on_capsule;
    // Called once when the tunnel ends, from the connection that carries it. Set it before datagram_access::observe,
    // which calls it when the tunnel ended before its user bound it.
    std::function<void()> on_finish;
    // The HTTP/3 WebTransport session of this extended CONNECT (http3::detail::webtransport_bridge), when there is
    // one.
    std::shared_ptr<void> session_bridge;
    std::function<std::optional<std::size_t>()> quic_limit;
    std::function<bool(std::span<const std::byte>)> quic_send;
    std::function<std::size_t()> quic_receive_limit;
    std::function<std::size_t()> quic_send_ceiling;
    std::function<task<void>()> quic_wait;
    // Received datagrams discarded because `incoming` was full (datagram_tunnel::dropped_incoming).
    std::uint64_t dropped = 0;
    bool active = false, ended = false;
    // No more stream data may follow (WebTransport after WT_CLOSE_SESSION): more fails the tunnel as malformed.
    bool input_closed = false;
    // The peer ended the stream in order (end_input) rather than resetting it.
    bool input_ended = false;
    // Capsules held for an observer that is not installed yet (datagram_access::hold_capsules).
    std::vector<std::pair<std::uint64_t, std::string>> held_capsules;

    // HTTP Datagrams are unreliable (RFC 9297): when the application has not received the 16 queued ones, a new
    // datagram is dropped, as a congested network would, and counted.
    void deliver(std::span<const std::byte> payload)
    {
        if (incoming.try_send(std::vector<std::byte>(payload.begin(), payload.end())) != send_status::sent)
        {
            ++dropped;
        }
    }

    void feed(std::string_view bytes)
    {
        try
        {
            if (input_closed && !bytes.empty())
            {
                throw capsule_error("HTTP capsule data after the end of the session");
            }
            parser.feed(
                bytes,
                [this](std::uint64_t type, std::string value)
                {
                    if (type == datagram_capsule)
                    {
                        deliver(as_bytes(value));
                    }
                    else if (on_capsule)
                    {
                        on_capsule(type, std::move(value));
                    }
                }
            );
            if (input_closed && !parser.idle())
            {
                throw capsule_error("HTTP capsule data after the end of the session");
            }
        }
        catch (const capsule_error&)
        {
            finish(std::current_exception());
            throw;
        }
    }

    void end_input()
    {
        input_ended = true;
        try
        {
            parser.finish();
        }
        catch (const capsule_error&)
        {
            finish(std::current_exception());
            throw;
        }
        finish();
    }

    void check_failure() const
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    void finish(std::exception_ptr error = {}) noexcept
    {
        if (ended)
        {
            return;
        }
        failure = std::move(error);
        ended = true;
        on_accept = {};
        quic_limit = {};
        quic_receive_limit = {};
        quic_send = {};
        quic_send_ceiling = {};
        quic_wait = {};
        on_capsule = {};
        incoming.close();
        notify_finish();
    }

    // Runs on_finish once, after the tunnel ended.
    void notify_finish() noexcept
    {
        if (auto observer = std::exchange(on_finish, {}))
        {
            try
            {
                observer();
            }
            catch (const std::exception&) // NOLINT(bugprone-empty-catch): an observer cannot fail the transport
            {
            }
        }
    }
};

struct datagram_access
{
    static datagram_tunnel bind(tunnel stream, const std::shared_ptr<detail::datagram_inbox>& inbox)
    {
        return {std::move(stream), inbox};
    }

    // A datagram already received and not yet taken by receive(), without waiting for one.
    static std::optional<std::vector<std::byte>> try_receive(datagram_tunnel& tunnel);
    // The inbox of a tunnel whose datagrams the connection delivers (HTTP/3), or null for the Capsule Protocol on a
    // byte stream.
    static detail::datagram_inbox* inbox(const datagram_tunnel& tunnel) noexcept;
    // Also collect the capsule types `accepts` selects and pass each to `observer` (CONNECT-IP, WebTransport). On
    // the Capsule Protocol path the observer runs inside receive(); with an inbox, when the connection reads. An
    // inbox first passes the capsules it held (hold_capsules); if the connection already ended the tunnel, its
    // on_finish then runs, so that a close capsule that came with the end is not lost.
    static void observe(
        datagram_tunnel& tunnel,
        capsule_parser::type_filter accepts,
        std::function<void(std::uint64_t, std::string)> observer
    );
    static void observe(
        detail::datagram_inbox& inbox,
        capsule_parser::type_filter accepts,
        std::function<void(std::uint64_t, std::string)> observer
    );
    // Until observe() installs an observer, keep the capsules `accepts` selects (at most 8; more fail the tunnel) for
    // it: the session that will read them starts after the connection may already have read some.
    static void hold_capsules(detail::datagram_inbox& inbox, capsule_parser::type_filter accepts);

    // What receive_any() found: a datagram, the end of the tunnel (`ended`), or neither when an observed capsule
    // arrived first.
    struct received
    {
        std::optional<std::vector<std::byte>> datagram;
        bool ended = false;
    };

    // receive() that also returns after an observed capsule on the Capsule Protocol path, so that a caller waiting
    // for configuration capsules is not held until the next datagram.
    static task<received> receive_any(datagram_tunnel& tunnel);
    // Writes one capsule reliably, after a DATAGRAM capsule that is being written.
    static task<void> send_capsule(datagram_tunnel& tunnel, std::uint64_t type, std::string_view value);
    // Ends the sending direction of the tunnel's stream.
    static task<void> shutdown_write(datagram_tunnel& tunnel);
    static std::size_t max_receive_payload_size(const datagram_tunnel& tunnel);
    static task<bool> wait_payload_size(const datagram_tunnel& tunnel, std::size_t minimum);
    static void prepare(request& outgoing);
    static void validate(const response& incoming, bool require_header = false);
};
} // namespace pace::http
