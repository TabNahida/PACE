#include "webrtc/sctp.hpp"

#include "tls/wire.hpp"

#include <algorithm>
#include <utility>

namespace pace::webrtc::detail
{
using namespace tls::wire;
using namespace std::chrono_literals;

namespace
{
constexpr auto table = []
{
    std::array<std::uint32_t, 256> values{};
    for (unsigned i = 0; i < values.size(); ++i)
    {
        auto n = i;
        for (int bit = 0; bit < 8; ++bit)
        {
            n = (n >> 1) ^ ((n & 1) ? 0x82f63b78u : 0u);
        }
        values[i] = n;
    }
    return values;
}();

std::uint32_t random_word()
{
    std::uint32_t value{};
    do
    {
        crypto::random_bytes(std::as_writable_bytes(std::span(&value, 1)));
    } while (!value);
    return value;
}

std::size_t limit(std::uint64_t advertised)
{
    constexpr std::size_t maximum = std::size_t{256} * 1024;
    return advertised ? std::min<std::uint64_t>(maximum, advertised) : maximum;
}

void parameter(buffer& out, unsigned kind, bytes body)
{
    while (out.size() % 4)
    {
        out.push_back(std::byte{});
    }
    integer(out, 2, kind);
    integer(out, 2, 4 + body.size());
    append(out, body);
}

template <typename Visit>
void parameters(bytes block, Visit visit)
{
    reader input(block);
    while (!input.empty())
    {
        const auto kind = input.integer(2);
        const auto size = input.integer(2);
        if (size < 4)
        {
            reject("invalid SCTP parameter length");
        }
        visit(kind, input.take(size - 4));
        if (!input.empty())
        {
            input.take((4 - size % 4) % 4);
        }
    }
}
} // namespace

std::uint32_t sctp_crc(bytes packet)
{
    std::uint32_t sum = ~0u;
    for (std::size_t i = 0; i < packet.size(); ++i)
    {
        const unsigned byte = i >= 8 && i < 12 ? 0 : as_uint(packet[i]);
        sum = table[(sum ^ byte) & 255] ^ (sum >> 8);
    }
    return ~sum;
}

sctp_engine::sctp_engine(bool active, const data_description& local, const data_description& peer)
    : send_limit(limit(peer.max_message_size))
    , active_(active)
    , local_port_(local.sctp_port)
    , remote_port_(peer.sctp_port)
    , receive_limit_(limit(local.max_message_size))
    , local_tag_(random_word())
    , first_(random_word())
    , next_(first_)
    , cumulative_(first_ - 1)
    , reset_next_(first_)
{
    if (!local_port_ || !remote_port_)
    {
        throw std::invalid_argument("missing SCTP port");
    }
    crypto::random_bytes(cookie_);
}

buffer sctp_engine::packet(unsigned type, unsigned flags, bytes payload) const
{
    buffer result;
    integer(result, 2, local_port_);
    integer(result, 2, remote_port_);
    integer(result, 4, type == 1 ? 0 : peer_tag_);
    integer(result, 4, 0);
    integer(result, 1, type);
    integer(result, 1, flags);
    integer(result, 2, payload.size() + 4);
    append(result, payload);
    while (result.size() % 4)
    {
        result.push_back(std::byte{});
    }
    if (result.size() > dtls_session::max_payload)
    {
        reject("SCTP packet exceeds DTLS payload");
    }
    const auto crc = sctp_crc(result);
    for (unsigned i = 0; i < 4; ++i)
    {
        result[8 + i] = std::byte(crc >> (i * 8));
    }
    return result;
}

buffer sctp_engine::initiate(bool reply) const
{
    buffer body;
    integer(body, 4, local_tag_);
    integer(body, 4, capacity);
    integer(body, 2, reply ? negotiated_ : streams);
    integer(body, 2, streams);
    integer(body, 4, first_);
    if (reply)
    {
        parameter(body, 7, cookie_);
    }
    parameter(body, 0xc000, {});               // Forward-TSN-Supported (RFC 3758)
    parameter(body, 0x8008, octets(130, 192)); // RE-CONFIG and FORWARD TSN
    return packet(reply ? 2 : 1, 0, body);
}

void sctp_engine::start(timer& control, buffer value, time now)
{
    control = {std::move(value), now + 1s, 0};
    output.push_back(control.packet);
}

void sctp_engine::retry(timer& control, time now)
{
    if (control.due > now)
    {
        return;
    }
    if (++control.retries > 6)
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "SCTP control");
    }
    control.due = now + 1s * (1u << std::min(control.retries, 4u));
    output.push_back(control.packet);
}

void sctp_engine::init(bytes body, bool reply, time now)
{
    reader input(body);
    const auto tag = input.integer(4);
    const auto rwnd = input.integer(4);
    const auto outgoing = input.integer(2);
    const auto inbound = input.integer(2);
    const auto tsn = input.integer(4);
    if (!tag || rwnd < 1500 || !outgoing || !inbound)
    {
        reject("invalid SCTP INIT");
    }
    if (established || (peer_tag_ && (tag != peer_tag_ || tsn != received_ + 1)))
    {
        return;
    }
    bytes cookie;
    bool forward_supported = false;
    parameters(
        input.take(input.remaining()),
        [&](unsigned type, bytes value)
        {
            if (type == 7 && reply)
            {
                cookie = value;
            }
            if (type == 0xc000)
            {
                if (!value.empty())
                {
                    reject("invalid SCTP Forward-TSN-Supported parameter");
                }
                forward_supported = true;
            }
            if (type == 0x8008 && std::ranges::find(value, std::byte{130}) != value.end())
            {
                reconfig_ = true;
            }
        }
    );
    if (reply && cookie.empty())
    {
        reject("missing SCTP cookie");
    }
    stats.partial_reliability = forward_supported;
    peer_tag_ = tag;
    received_ = tsn - 1;
    reset_peer_ = tsn;
    negotiated_ = static_cast<std::uint16_t>(std::min({static_cast<unsigned>(streams), inbound, outgoing}));
    peer_window_ = rwnd;
    if (reply)
    {
        echoing_ = true;
        start(handshake_, packet(10, 0, cookie), now);
    }
    else
    {
        // The cookie is an unpredictable token scoped to this authenticated
        // DTLS association. Simultaneous INIT retains the local TSN and tag.
        cookie_issued_ = true;
        output.push_back(initiate(true));
    }
}

void sctp_engine::chunk(unsigned type, unsigned flags, bytes body, time now)
{
    switch (type)
    {
        case 1:
        case 2:
            init(body, type == 2, now);
            return;
        case 10:
            if (cookie_issued_ && crypto::constant_time_equal(cookie_, body))
            {
                output.push_back(packet(11, 0, {}));
                established = true;
            }
            return;
        case 11:
            if (echoing_ && body.empty())
            {
                established = true;
            }
            return;
        case 6:
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "SCTP ABORT");
        default:
            break;
    }
    if (!established)
    {
        return;
    }
    switch (type)
    {
        case 0:
            data(flags, body);
            break;
        case 3:
            acknowledge(body, now);
            break;
        case 4:
            if (body.size() <= dtls_session::max_payload - 19)
            {
                output.push_back(packet(5, 0, body));
            }
            break;
        case 7:
            if (body.size() != 4)
            {
                reject("invalid SCTP SHUTDOWN");
            }
            if (tx_.empty())
            {
                output.push_back(packet(8, 0, {}));
            }
            break;
        case 14:
            stopped = true;
            break;
        case 192:
            if (stats.partial_reliability)
            {
                skip(body);
            }
            else
            {
                // Unknown chunk type (cause 6), including the offending chunk.
                buffer cause;
                integer(cause, 2, 6);
                integer(cause, 2, body.size() + 8);
                append(cause, octets(192, flags));
                integer(cause, 2, body.size() + 4);
                append(cause, body);
                if (cause.size() <= dtls_session::max_payload - 19)
                {
                    output.push_back(packet(9, 0, cause));
                }
            }
            break;
        case 130:
            if (reconfig_)
            {
                reconfigure(body);
            }
            break;
        default:
            break;
    }
}

void sctp_engine::ingest(bytes value, time now)
{
    if (value.size() < 16 || value.size() % 4 || stopped)
    {
        return;
    }
    reader input(value);
    if (input.integer(2) != remote_port_ || input.integer(2) != local_port_)
    {
        return;
    }
    const auto tag = input.integer(4);
    const bool initial = as_uint(value[12]) == 1;
    if (tag != (initial ? 0 : local_tag_))
    {
        return;
    }
    auto crc = sctp_crc(value);
    for (unsigned i = 0; i < 4; ++i)
    {
        if (input.integer(1) != ((crc >> (i * 8)) & 255))
        {
            return;
        }
    }
    bool ack = false;
    while (!input.empty())
    {
        const auto type = input.integer(1);
        const auto flags = input.integer(1);
        const auto size = input.integer(2);
        if (size < 4)
        {
            reject("invalid SCTP chunk size");
        }
        const auto body = input.take(size - 4);
        input.take((4 - size % 4) % 4);
        if ((type == 1 || type == 2) && value.size() != 12 + ((size + 3) & ~3u))
        {
            reject("bundled SCTP INIT");
        }
        if (type > 14 && type < 128)
        {
            break;
        }
        if (output.size() >= 256)
        {
            reject("excessive SCTP control backlog");
        }
        chunk(type, flags, body, now);
        if ((type == 0 || (type == 192 && stats.partial_reliability)) && established)
        {
            ack = true;
        }
    }
    if (ack)
    {
        sack();
    }
}

sctp_engine::time sctp_engine::advance(time now)
{
    if (stopped)
    {
        return time::max();
    }
    if (!established)
    {
        if (handshake_.packet.empty())
        {
            start(handshake_, initiate(false), now);
        }
        else
        {
            retry(handshake_, now);
        }
        return handshake_.due;
    }
    expire(now);
    resets(now);
    transmit(now);
    forward(now);
    const auto data_due =
        sent_ && !tx_.front().abandoned() ? tx_.front().sent + std::max(rto_, tx_.front().probe_interval) : time::max();
    return std::min({reset_timer_.due, data_due, probe_due_, next_expiry_, forward_timer_.due});
}

void sctp_engine::stop() noexcept
{
    stopped = true;
    // Handles may outlive the pump. Preserve their completed inboxes only.
    for (auto& [id, channel] : channels_)
    {
        channel->closing = channel->retired = channel->incoming_reset = true;
    }
    channels_.clear();
    incoming.clear();
    tx_.clear();
    output.clear();
    gaps_.clear();
    partial_.clear();
    unordered_.clear();
    pending_reset_.reset();
    sent_reset_.reset();
    reset_timer_ = {};
    forward_timer_ = {};
    handshake_ = {};
    sent_ = messages_ = fragments_ = 0;
    stats.buffered_bytes = stats.received_bytes = stats.open_channels = 0;
}

void sctp_engine::respond(std::uint32_t number, unsigned result)
{
    buffer body;
    buffer out;
    integer(body, 4, number);
    integer(body, 4, result);
    parameter(out, 16, body);
    output.push_back(packet(130, 0, out));
}

void sctp_engine::reconfigure(bytes payload)
{
    parameters(
        payload,
        [&](unsigned kind, bytes value)
        {
            reader input(value);
            if (kind == 13) // Outgoing SSN Reset Request
            {
                auto number = input.integer(4);
                input.integer(4);
                auto last = input.integer(4);
                if (number != reset_peer_)
                {
                    respond(number, number == reset_peer_ - 1 ? 1 : 5);
                    return;
                }
                reset_request request{number, last, {}};
                while (!input.empty())
                {
                    auto id = input.integer(2);
                    if (id >= negotiated_)
                    {
                        reject("invalid SCTP reset stream");
                    }
                    request.ids.push_back(static_cast<std::uint16_t>(id));
                }
                if (request.ids.empty())
                {
                    for (auto& [id, ch] : channels_)
                    {
                        request.ids.push_back(id);
                    }
                }
                pending_reset_ = std::move(request);
                if (static_cast<std::int32_t>(last - received_) > 0)
                {
                    respond(number, 6);
                }
            }
            else if (kind == 16 && sent_reset_)
            {
                const auto number = input.integer(4);
                const auto result = input.integer(4);
                if (number != sent_reset_->number || result == 6)
                {
                    return;
                }
                if (result > 1)
                {
                    reject("peer refused SCTP stream reset");
                }
                for (auto id : sent_reset_->ids)
                {
                    channels_.at(id)->outgoing_reset = true;
                }
                sent_reset_.reset();
                reset_timer_ = {};
            }
        }
    );
}

void sctp_engine::resets(time now)
{
    if (pending_reset_ && static_cast<std::int32_t>(pending_reset_->last - received_) <= 0)
    {
        for (auto id : pending_reset_->ids)
        {
            if (auto it = channels_.find(id); it != channels_.end())
            {
                it->second->incoming_reset = true;
                it->second->closing = true;
            }
            expected_[id] = 0;
        }
        respond(reset_peer_++, 1);
        pending_reset_.reset();
    }
    std::vector<std::uint16_t> ids;
    for (auto it = channels_.begin(); it != channels_.end();)
    {
        auto& ch = *it->second;
        if (ch.outgoing_reset && ch.incoming_reset)
        {
            // Accepted handles may drain after stream reuse. Unaccepted
            // streams still belong to our backlog and share its byte limit.
            if (!ch.pending_accept)
            {
                stats.received_bytes -= ch.queued_bytes;
                messages_ -= ch.inbox.size();
            }
            ch.retired = true;
            const auto id = it->first;
            if (ch.opened)
            {
                --stats.open_channels;
            }
            it = channels_.erase(it);
            assemble(id);
            continue;
        }
        // Do not wait for unrelated streams to empty before issuing a reset.
        if (ch.closing && !ch.outgoing_reset
            && (!ch.last_assigned || static_cast<std::int32_t>(cumulative_ - *ch.last_assigned) >= 0))
        {
            ids.push_back(it->first);
        }
        ++it;
    }
    if (sent_reset_)
    {
        retry(reset_timer_, now);
    }
    else if (!ids.empty())
    {
        buffer body;
        buffer out;
        integer(body, 4, reset_next_);
        integer(body, 4, reset_peer_ - 1);
        const auto last = static_cast<std::uint32_t>(cumulative_ + sent_);
        integer(body, 4, last);
        for (auto id : ids)
        {
            integer(body, 2, id);
        }
        parameter(out, 13, body);
        sent_reset_ = reset_request{reset_next_++, last, std::move(ids)};
        start(reset_timer_, packet(130, 0, out), now);
    }
}
} // namespace pace::webrtc::detail
