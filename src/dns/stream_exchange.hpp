#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/net/stream_io.hpp>
#include "dns/wire.hpp"

#include <map>

namespace pace::dns
{
template <byte_stream Stream>
task<std::string> framed_exchange(Stream& stream, const std::string& question)
{
    if (question.size() > 65535)
    {
        throw std::length_error("DNS question too large");
    }
    std::string frame;
    wire::append16(frame, static_cast<std::uint16_t>(question.size()));
    frame += question;
    co_await stream.write_all(as_bytes(frame));
    auto header = co_await pace::read_exact(stream, 2);
    auto size = static_cast<unsigned char>(header[0]) * 256u + static_cast<unsigned char>(header[1]);
    if (size < 12)
    {
        wire::malformed();
    }
    co_return co_await pace::read_exact(stream, size);
}
} // namespace pace::dns

namespace pace::dns
{
inline std::string endpoint_key(const tcp::endpoint& ep)
{
    return "[" + ep.address + "%" + std::to_string(ep.scope_id) + "]:" + std::to_string(ep.port);
}

/// Each operation owns its stream while suspended. Overlapping questions use independent connections.
template <byte_stream Stream>
class stream_pool
{
    std::map<std::string, Stream> idle_;

public:
    template <class Connect>
    task<wire::message> exchange(const tcp::endpoint& server, const wire::question& q, bool strict, Connect connect)
    {
        auto key = endpoint_key(server);
        auto node = idle_.extract(key);
        std::optional<Stream> stream;
        std::string packet;
        if (node)
        {
            stream.emplace(std::move(node.mapped()));
            // The server can close an idle connection between questions.
            try
            {
                packet = co_await framed_exchange(*stream, q.packet);
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::timed_out || e.code() == std::errc::operation_canceled
                    || e.code().category() == error_category())
                {
                    throw;
                }
                stream.reset();
            }
        }
        if (!stream)
        {
            stream.emplace(co_await connect(server));
            packet = co_await framed_exchange(*stream, q.packet);
        }
        auto msg = wire::decode(packet);
        if (!wire::matches(msg, q, strict) || (msg.flags & 0x0200))
        {
            wire::malformed();
        }
        idle_.try_emplace(std::move(key), std::move(*stream));
        co_return msg;
    }
};
} // namespace pace::dns
