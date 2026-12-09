#include "dns/custom.hpp"

#include <pace/net/stream_io.hpp>
#include <pace/runtime/this_context.hpp>
#include "dns/transport.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::dns
{
close_on_cancel::close_on_cancel(io_context& io, const cancellation_token& token, unique_function<void()> close)
{
    auto shared = std::make_shared<unique_function<void()>>(std::move(close));
    // A passed deadline wakes no wait by itself, so it needs its own timer.
    if (const auto expires = token.expires().time(); expires != deadline::clock::time_point::max())
    {
        expired_ = io.call_at(expires, [shared] { (*shared)(); });
    }
    cancelled_ = io.on_cancel(token, [shared](std::error_code) { (*shared)(); });
}

custom_streams::~custom_streams()
{
    for (auto& [key, idle] : idle_)
    {
        release(idle->stream);
    }
}

namespace
{
task<wire::message> framed_query(any_stream& stream, const wire::question& q, bool strict)
{
    const auto token = co_await this_task::cancellation();
    std::string frame;
    wire::append16(frame, static_cast<std::uint16_t>(q.packet.size()));
    frame += q.packet;
    try
    {
        const close_on_cancel guard(this_context(), token, [&stream] { stream.close(); });
        co_await stream.write_all(as_bytes(frame));
        const auto header = co_await pace::read_exact(stream, 2);
        const auto size = static_cast<std::size_t>(header[0]) * 256u + static_cast<std::size_t>(header[1]);
        const auto packet = co_await pace::read_exact(stream, size);
        auto reply = wire::decode_reply(as_string_view(packet), q, strict, false);
        // One query at a time per stream: anything but its reply is a protocol error.
        if (!reply || (reply->flags & 0x0200))
        {
            wire::malformed();
        }
        co_return std::move(*reply);
    }
    catch (const std::system_error&)
    {
        stream.close();
        token.throw_if_cancelled();
        throw;
    }
}
} // namespace

task<wire::message> custom_udp_query(
    const custom_transport& via,
    const tcp::endpoint& server,
    const wire::question& q,
    bool strict
)
{
    const auto peer = datagram_peer(server);
    const auto token = co_await this_task::cancellation();
    auto path = co_await via.open_datagram(peer);
    // The application's handle releases its session on close(), which destruction alone need not do.
    const close_at_exit release{path};
    // Replies are not limited to the advertised payload size of PACE's own queries.
    std::vector<std::byte> buffer(65535);
    try
    {
        const close_on_cancel guard(this_context(), token, [&path] { path.close(); });
        co_await path.send_to(as_bytes(q.packet), peer);
        for (;;)
        {
            const auto packet = co_await path.receive_from(buffer);
            const auto data = as_string_view(std::span<const std::byte>(buffer).first(packet.size));
            if (!same_peer(packet.sender, peer) || data.size() < 2 || data.compare(0, 2, q.packet, 0, 2) != 0)
            {
                continue;
            }
            if (auto msg = wire::decode_reply(data, q, strict, packet.truncated))
            {
                co_return std::move(*msg);
            }
        }
    }
    catch (const std::system_error&)
    {
        token.throw_if_cancelled();
        throw;
    }
}

task<wire::message> custom_streams::exchange(
    const custom_transport& via,
    const tcp::endpoint& server,
    const wire::question& question,
    bool strict,
    std::chrono::milliseconds idle_timeout
)
{
    const auto key = endpoint_key(server);
    std::optional<any_stream> stream;
    if (const auto it = idle_.find(key); it != idle_.end())
    {
        it->second->expiry.cancel();
        stream = std::exchange(it->second->stream, std::nullopt);
        idle_.erase(it);
        if (stream && !stream->is_open())
        {
            release(stream);
        }
    }
    for (bool reused = stream.has_value();; reused = false)
    {
        if (!stream)
        {
            stream.emplace(co_await via.open_stream(server));
        }
        auto current = std::move(*stream);
        stream.reset();
        try
        {
            auto reply = co_await framed_query(current, question, strict);
            keep(key, std::move(current), idle_timeout);
            co_return reply;
        }
        catch (const std::system_error& e)
        {
            if (!reused || e.code() == std::errc::operation_canceled || e.code() == std::errc::timed_out
                || e.code().category() == error_category())
            {
                throw;
            }
            // The peer may have closed the idle stream before this query: retry once on a new stream.
        }
    }
}

void custom_streams::keep(const std::string& key, any_stream stream, std::chrono::milliseconds idle_timeout)
{
    if (idle_timeout.count() <= 0 || !stream.is_open() || idle_.contains(key))
    {
        stream.close();
        return;
    }
    auto idle = std::make_shared<idle_stream>();
    idle->stream.emplace(std::move(stream));
    idle->expiry = this_context().call_after(
        idle_timeout,
        [weak = std::weak_ptr(idle)]
        {
            if (auto entry = weak.lock())
            {
                release(entry->stream);
            }
        }
    );
    idle_.emplace(key, std::move(idle));
}

std::shared_ptr<const transport> custom_dns_transport(custom_transport via)
{
    if (!via.open_datagram && !via.open_stream)
    {
        throw std::invalid_argument("a custom DNS transport needs open_datagram or open_stream");
    }
    auto route = std::make_shared<const custom_transport>(std::move(via));
    return std::make_shared<const transport>(transport{
        .default_port = 53,
        .fallback_port = {},
        .create = {},
        .bootstrap = {},
        .via = std::move(route),
        .plaintext = true
    });
}
} // namespace pace::dns
