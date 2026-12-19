#include "runtime/utf8.hpp"
#include "tls/wire.hpp"
#include "webrtc/sctp.hpp"

#include <algorithm>

namespace pace::webrtc::detail
{
using namespace tls::wire;

namespace
{
constexpr unsigned control = 50, string_data = 51, binary_data = 53, empty_string = 56, empty_binary = 57;

bool valid_name(std::string_view value)
{
    return value.size() <= 65535 && pace::detail::valid_utf8(value);
}
} // namespace

stream sctp_engine::open(std::string label, std::string protocol)
{
    if (!established || stopped)
    {
        throw std::logic_error("SCTP association is not connected");
    }
    if (!valid_name(label) || !valid_name(protocol))
    {
        throw std::invalid_argument("invalid DCEP label or protocol");
    }
    std::uint16_t id = active_ ? 0 : 1;
    while (id < negotiated_ && channels_.contains(id))
    {
        id += 2;
    }
    if (id >= negotiated_)
    {
        throw std::length_error("no available SCTP stream");
    }
    auto channel = std::make_shared<channel_state>();
    channel->id = id;
    channel->label = std::move(label);
    channel->protocol = std::move(protocol);
    auto message = buffer_of(3, 0, 1, 0, 0, 0, 0, 0);
    integer(message, 2, channel->label.size());
    integer(message, 2, channel->protocol.size());
    append(message, text(channel->label));
    append(message, text(channel->protocol));
    if (stats.buffered_bytes + message.size() > capacity || tx_.size() >= 1024)
    {
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space), "DCEP OPEN");
    }
    channels_.emplace(id, channel);
    enqueue(*channel, control, message);
    return channel;
}

void sctp_engine::reset(channel_state& channel)
{
    if (!reconfig_)
    {
        throw std::system_error(std::make_error_code(std::errc::not_supported), "SCTP reset not negotiated");
    }
    channel.closing = true;
}

void sctp_engine::deliver(std::uint16_t id, std::uint32_t ppid, buffer message)
{
    auto [it, inserted] = channels_.try_emplace(id);
    if (inserted)
    {
        it->second = std::make_shared<channel_state>();
        it->second->id = id;
    }
    auto& channel = *it->second;
    if (channel.closing && (!channel.opened || ppid == control))
    {
        return;
    }
    if (ppid == control)
    {
        if (!inserted && !channel.opened && std::ranges::equal(message, octets(2)))
        {
            channel.opened = true;
            ++stats.open_channels;
            return;
        }
        // Unsupported channel types are rejected with a stream reset and no ACK.
        if (!inserted || (id % 2) != (active_ ? 1 : 0) || message.size() < 12 || message[0] != std::byte{3}
            || message[1] != std::byte{} || incoming.size() >= streams)
        {
            reset(channel);
            return;
        }
        reader fields(bytes(message).subspan(8));
        const auto label_size = fields.integer(2), protocol_size = fields.integer(2);
        if (label_size + protocol_size != fields.remaining())
        {
            reset(channel);
            return;
        }
        auto label = chars(fields.take(label_size));
        auto protocol = chars(fields.take(protocol_size));
        if (!valid_name(label) || !valid_name(protocol))
        {
            reset(channel);
            return;
        }
        channel.label = label;
        channel.protocol = protocol;
        channel.opened = true;
        ++stats.open_channels;
        enqueue(channel, control, octets(2));
        incoming.push_back(it->second);
        return;
    }
    if (!channel.opened || (ppid != string_data && ppid != binary_data && ppid != empty_binary && ppid != empty_string)
        || (ppid == string_data && !pace::detail::valid_utf8(chars(message))))
    {
        reset(channel);
        return;
    }
    if (ppid == empty_string || ppid == empty_binary)
    {
        message.clear();
    }
    channel.queued_bytes += message.size();
    ++messages_;
    stats.received_bytes += message.size();
    if (ppid == string_data || ppid == empty_string)
    {
        channel.inbox.emplace_back(std::string(chars(message)));
    }
    else
    {
        channel.inbox.emplace_back(std::move(message));
    }
}

bool sctp_engine::send(channel_state& channel, bytes payload, bool is_text)
{
    if (stopped || channel.closing || !channel.opened)
    {
        throw std::system_error(std::make_error_code(std::errc::broken_pipe), "DataChannel closed");
    }
    if (payload.size() > send_limit)
    {
        throw std::length_error("DataChannel message exceeds negotiated limit");
    }
    if (stats.buffered_bytes + std::max<std::size_t>(1, payload.size()) > capacity || tx_.size() >= 1024)
    {
        return false;
    }
    if (is_text && !pace::detail::valid_utf8(chars(payload)))
    {
        throw std::invalid_argument("invalid DataChannel UTF-8");
    }
    if (payload.empty())
    {
        enqueue(channel, is_text ? empty_string : empty_binary, octets(0));
    }
    else
    {
        enqueue(channel, is_text ? string_data : binary_data, payload);
    }
    return true;
}

std::optional<channel_message> sctp_engine::receive(channel_state& channel)
{
    if (channel.inbox.empty())
    {
        return {};
    }
    const auto before = window();
    auto result = std::move(channel.inbox.front());
    channel.inbox.pop_front();
    if (!channel.retired)
    {
        --messages_;
        const auto size = std::visit([](auto& value) { return value.size(); }, result);
        stats.received_bytes -= size;
        channel.queued_bytes -= size;
    }
    if (!stopped && (before < mtu || window() - before >= mtu))
    {
        sack();
    }
    return result;
}
} // namespace pace::webrtc::detail
