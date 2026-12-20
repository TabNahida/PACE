#include "runtime/utf8.hpp"
#include "tls/wire.hpp"
#include "webrtc/sctp.hpp"

#include <algorithm>
#include <limits>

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

stream sctp_engine::open(std::string label, std::string protocol, data_channel_options options)
{
    if (!established || stopped)
    {
        throw std::logic_error("SCTP association is not connected");
    }
    if (!valid_name(label) || !valid_name(protocol))
    {
        throw std::invalid_argument("invalid DCEP label or protocol");
    }
    const auto lifetime = options.max_packet_lifetime;
    if (lifetime
        && (options.max_retransmits || lifetime->count() < 0
            || lifetime->count() > std::numeric_limits<std::uint32_t>::max()))
    {
        throw std::invalid_argument("invalid DataChannel delivery limits");
    }
    if ((lifetime || options.max_retransmits) && !stats.partial_reliability)
    {
        throw std::system_error(std::make_error_code(std::errc::not_supported), "PR-SCTP not negotiated");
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
    channel->options = options;
    const auto type = (options.ordered ? 0 : 0x80) | (lifetime ? 2 : (options.max_retransmits ? 1 : 0));
    auto message = buffer_of(3, type, 1, 0);
    integer(message, 4, lifetime ? lifetime->count() : options.max_retransmits.value_or(0));
    integer(message, 2, channel->label.size());
    integer(message, 2, channel->protocol.size());
    append(message, text(channel->label));
    append(message, text(channel->protocol));
    if (!can_queue(message.size()))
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

void sctp_engine::deliver(std::uint16_t id, std::uint32_t ppid, buffer message, bool unordered)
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
    // Chromium marks ACK unordered for unordered channels. Accept only
    // the exact ACK of our pending OPEN. Never relax OPEN or ordered streams.
    const bool ack = ppid == control && !inserted && !channel.opened && std::ranges::equal(message, octets(2));
    if (unordered && ((ppid == control && !ack) || inserted || channel.options.ordered))
    {
        reset(channel);
        return;
    }
    if (ppid == control)
    {
        if (ack)
        {
            channel.opened = true;
            ++stats.open_channels;
            return;
        }
        // Unsupported channel types are rejected with a stream reset and no ACK.
        if (!inserted || (id % 2) != (active_ ? 1 : 0) || message.size() < 12 || message[0] != std::byte{3}
            || incoming.size() >= streams || !can_queue(1))
        {
            reset(channel);
            return;
        }
        const auto type = as_uint(message[1]);
        const auto mode = type & 0x7f;
        if (mode > 2 || (mode && !stats.partial_reliability))
        {
            reset(channel);
            return;
        }
        reader fields(bytes(message).subspan(4));
        const auto parameter = fields.integer(4);
        channel.options.ordered = !(type & 0x80);
        if (mode == 1)
        {
            channel.options.max_retransmits = parameter;
        }
        else if (mode == 2)
        {
            channel.options.max_packet_lifetime = std::chrono::milliseconds(parameter);
        }
        const auto label_size = fields.integer(2);
        const auto protocol_size = fields.integer(2);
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
        channel.pending_accept = true;
        incoming.push_back(it->second);
        return;
    }
    // User DATA from an unordered peer can overtake its reliable ACK.
    // A locally pending OPEN already has a stream and delivery policy.
    if ((!channel.opened && !unordered)
        || (ppid != string_data && ppid != binary_data && ppid != empty_binary && ppid != empty_string)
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

bool sctp_engine::send(channel_state& channel, bytes payload, bool is_text, time now)
{
    if (stopped || channel.closing || !channel.opened)
    {
        throw std::system_error(std::make_error_code(std::errc::broken_pipe), "DataChannel closed");
    }
    if (payload.size() > send_limit)
    {
        throw std::length_error("DataChannel message exceeds negotiated limit");
    }
    if (!can_queue(std::max<std::size_t>(1, payload.size())))
    {
        return false;
    }
    if (is_text && !pace::detail::valid_utf8(chars(payload)))
    {
        throw std::invalid_argument("invalid DataChannel UTF-8");
    }
    if (payload.empty())
    {
        enqueue(channel, is_text ? empty_string : empty_binary, octets(0), now);
    }
    else
    {
        enqueue(channel, is_text ? string_data : binary_data, payload, now);
    }
    return true;
}

stream sctp_engine::accept()
{
    auto channel = std::move(incoming.front());
    incoming.pop_front();
    channel->pending_accept = false;
    if (channel->retired && !channel->inbox.empty())
    {
        // A reset can complete before the application calls accept(). The
        // completed inbox now belongs entirely to the caller.
        stats.received_bytes -= channel->queued_bytes;
        messages_ -= channel->inbox.size();
        update_window();
    }
    return channel;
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
    if (!stopped && (!channel.retired || channel.pending_accept))
    {
        --messages_;
        const auto size = std::visit([](auto& value) { return value.size(); }, result);
        stats.received_bytes -= size;
        channel.queued_bytes -= size;
    }
    if (!stopped && (before < mtu || window() - before >= mtu))
    {
        update_window();
    }
    return result;
}
} // namespace pace::webrtc::detail
