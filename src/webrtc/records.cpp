#include "webrtc/transport.hpp"

#include <algorithm>
#include <utility>

namespace pace::webrtc::detail
{
using namespace tls::wire;

namespace
{
constexpr auto tag_overhead = 8 + crypto::aead::tag_size;
constexpr std::uint64_t record_limit = 1ULL << 23;

buffer aad(bytes header, std::size_t length)
{
    // RFC 6347: epoch || sequence || type || version || plaintext length.
    auto data = copy(header.subspan(3, 8));
    append(data, header.first(3));
    integer(data, 2, length);
    return data;
}

auto nonce(bytes salt, bytes explicit_iv)
{
    std::array<std::byte, 12> result{};
    std::ranges::copy(salt, result.begin());
    std::ranges::copy(explicit_iv, result.begin() + 4);
    return result;
}
} // namespace

buffer dtls_engine::encode(unsigned type, unsigned epoch, bytes payload)
{
    if (sequence_[epoch] >= record_limit)
    {
        throw std::length_error("DTLS record limit reached, establish fresh keys");
    }
    auto result = buffer_of(type, 0xfe, 0xfd, 0, epoch, 0, 0);
    integer(result, 4, sequence_[epoch]++);
    integer(result, 2, payload.size() + (epoch ? tag_overhead : 0));
    if (!epoch)
    {
        append(result, payload);
        return result;
    }
    // Each retransmission has its own record number and explicit nonce.
    result.resize(13 + tag_overhead + payload.size());
    std::copy_n(result.begin() + 3, 8, result.begin() + 13);
    std::ranges::copy(payload, result.begin() + 21);
    if (!tx_)
    {
        throw std::logic_error("missing DTLS transmit keys");
    }
    tx_->cipher.seal(
        nonce(tx_->salt, bytes(result).subspan(13, 8)),
        aad(result, payload.size()),
        std::span(result).subspan(21)
    );
    return result;
}

void dtls_engine::decrypt(bytes packet)
{
    if (!rx_ || packet.size() < 13 + tag_overhead || packet.size() > 13 + tag_overhead + 16384)
    {
        return;
    }
    std::uint64_t number = 0;
    for (auto b : packet.subspan(5, 6))
    {
        number = (number << 8) | as_uint(b);
    }
    if (number <= highest_ && (highest_ - number >= 64 || (window_ >> (highest_ - number) & 1)))
    {
        return;
    }
    auto data = copy(packet.subspan(21));
    const auto size = data.size() - crypto::aead::tag_size;
    if (!rx_->cipher.open(nonce(rx_->salt, packet.subspan(13, 8)), aad(packet, size), data))
    {
        return;
    }
    // Never move the replay window on a failed authentication.
    if (number > highest_)
    {
        auto shift = number - highest_;
        window_ = shift >= 64 ? 0 : window_ << shift;
        highest_ = number;
    }
    window_ |= std::uint64_t{1} << (highest_ - number);
    dispatch(as_uint(packet[0]), 1, bytes(data).first(size));
}

void dtls_engine::ingest(bytes datagram)
{
    while (datagram.size() >= 13 && !closed_)
    {
        reader header(datagram);
        const auto type = header.integer(1);
        const auto version = header.integer(2);
        const auto epoch = header.integer(2);
        header.take(6);
        const auto length = header.integer(2);
        if (length > header.remaining())
        {
            return;
        }
        const auto packet = datagram.first(13 + length);
        datagram = datagram.subspan(packet.size());
        if (epoch == 0 && !ready() && (version == 0xfefd || version == 0xfeff) && length <= 16384)
        {
            dispatch(type, 0, packet.subspan(13));
        }
        else if (epoch == 1 && version == 0xfefd)
        {
            if (rx_ && ccs_)
            {
                decrypt(packet);
            }
            else if (deferred_.size() < 8 && packet.size() <= 16384 + 13 + tag_overhead)
            {
                // A Finished may overtake the key exchange or ChangeCipherSpec.
                deferred_.push_back(copy(packet));
            }
        }
        if (rx_ && ccs_ && !deferred_.empty())
        {
            for (auto& saved : std::exchange(deferred_, {}))
            {
                if (!closed_)
                {
                    decrypt(saved);
                }
            }
        }
    }
}

void dtls_engine::dispatch(unsigned type, unsigned epoch, bytes payload)
{
    if (type == 20 && !epoch && payload.size() == 1 && payload[0] == std::byte{1})
    {
        ccs_ = true;
    }
    else if (type == 22)
    {
        if (!ready())
        {
            fragments(payload, epoch);
        }
        else if (!client_ && epoch && std::ranges::equal(payload, peer_finished_))
        {
            // The server's final flight may have been lost. Only an authenticated
            // retry of the client's Finished can trigger another response.
            retransmit();
        }
    }
    else if (type == 21 && payload.size() == 2)
    {
        closed_ = true;
        if (!ready() || as_uint(payload[1]) != 0 || as_uint(payload[0]) != 1)
        {
            reject("DTLS peer alert");
        }
    }
    else if (type == 23 && epoch && ready() && application_.size() < 32)
    {
        application_.push_back(copy(payload));
    }
}

void dtls_engine::queue(unsigned type, unsigned epoch, bytes payload)
{
    flight_.push_back({type, epoch, copy(payload)});
    outbound_.push_back(encode(type, epoch, payload));
}

void dtls_engine::retransmit()
{
    for (const auto& entry : flight_)
    {
        outbound_.push_back(encode(entry.type, entry.epoch, entry.data));
    }
}

std::vector<buffer> dtls_engine::drain()
{
    return std::exchange(outbound_, {});
}

std::vector<buffer> dtls_engine::drain_datagrams()
{
    // RFC 6347 §4.1.1. Keep whole records in wire order. Reserve space for the
    // Finished following ChangeCipherSpec so the network cannot reorder them.
    constexpr auto limit = 13 + tag_overhead + dtls_session::max_payload;
    auto records = drain();
    if (records.size() < 2)
    {
        return records;
    }
    std::vector<buffer> packets;
    for (std::size_t i = 0; i < records.size(); ++i)
    {
        auto& current = records[i];
        auto needed = current.size();
        if (current.front() == std::byte{20} && i + 1 < records.size())
        {
            needed += records[i + 1].size();
        }
        if (packets.empty() || packets.back().size() + needed > limit)
        {
            packets.push_back(std::move(current));
        }
        else
        {
            append(packets.back(), current);
        }
    }
    return packets;
}

buffer dtls_engine::write(bytes data)
{
    if (!ready() || closed_)
    {
        throw std::logic_error("DTLS is not connected");
    }
    if (data.size() > dtls_session::max_payload)
    {
        throw std::length_error("DTLS application packet too large");
    }
    return encode(23, 1, data);
}

buffer dtls_engine::shutdown()
{
    if (!ready() || closed_)
    {
        return {};
    }
    closed_ = true;
    return encode(21, 1, octets(1, 0));
}

buffer dtls_engine::fail(alert_description description)
{
    // Do not reply to a peer's fatal alert. A client awaiting the server's
    // Finished has already sent ChangeCipherSpec and must encrypt its alert.
    if (closed_ || ready())
    {
        return {};
    }
    closed_ = true;
    return encode(21, client_ && expected_ == finished ? 1 : 0, octets(2, description));
}

std::optional<buffer> dtls_engine::read()
{
    if (application_.empty())
    {
        return {};
    }
    auto result = std::move(application_.front());
    application_.pop_front();
    return result;
}
} // namespace pace::webrtc::detail
