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
    std::function<std::optional<std::size_t>()> quic_limit;
    std::function<bool(std::span<const std::byte>)> quic_send;
    std::function<std::size_t()> quic_receive_limit;
    std::function<std::size_t()> quic_send_ceiling;
    std::function<task<void>()> quic_wait;
    // Received datagrams discarded because `incoming` was full (datagram_tunnel::dropped_incoming).
    std::uint64_t dropped = 0;
    bool active = false, ended = false;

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
            parser.feed(bytes, [this](std::uint64_t, const std::string& value) { deliver(as_bytes(value)); });
        }
        catch (const capsule_error&)
        {
            finish(std::current_exception());
            throw;
        }
    }

    void end_input()
    {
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
        incoming.close();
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
    static std::size_t max_receive_payload_size(const datagram_tunnel& tunnel);
    static task<bool> wait_payload_size(const datagram_tunnel& tunnel, std::size_t minimum);
    static void prepare(request& outgoing);
    static void validate(const response& incoming, bool require_header = false);
};
} // namespace pace::http
