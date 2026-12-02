#pragma once

#include <pace/http/datagram.hpp>
#include <pace/runtime/channel.hpp>
#include "http/capsule.hpp"

namespace pace::http
{
struct datagram_inbox
{
    explicit datagram_inbox(io_context& io)
        : incoming(io, 16)
    {
    }

    capsule_parser parser;
    channel<std::string> incoming;
    std::function<void()> on_accept;
    std::function<std::optional<std::size_t>()> quic_limit;
    std::function<bool(std::span<const std::byte>)> quic_send;
    bool active = false, ended = false;

    void feed(std::string_view bytes)
    {
        parser.feed(bytes, [this](std::uint64_t, std::string value) { incoming.try_send(std::move(value)); });
    }

    void finish() noexcept
    {
        ended = true;
        on_accept = {};
        quic_limit = {};
        quic_send = {};
        incoming.close();
    }
};

struct datagram_access
{
    static datagram_tunnel bind(tunnel stream, const std::shared_ptr<datagram_inbox>& inbox)
    {
        return {std::move(stream), inbox};
    }

    static void prepare(request& outgoing);
    static void validate(const response& incoming, bool require_header = false);
};
} // namespace pace::http
