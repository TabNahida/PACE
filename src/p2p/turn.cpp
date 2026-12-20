#include "p2p/turn.hpp"

#include <pace/runtime/operation.hpp>
#include "p2p/checks.hpp"
#include "p2p/stun.hpp"
#include "p2p/stun_wire.hpp"

#include <array>
#include <system_error>

namespace pace::p2p
{
namespace
{
using namespace stun_wire;
using namespace std::chrono_literals;
constexpr unsigned allocate_method = 3, refresh = 4, create_permission = 8;
constexpr unsigned send_indication = 0x16, data_indication = 0x17;
constexpr unsigned lifetime = 0xd, peer_address = 0x12, data_attr = 0x13, realm = 0x14, nonce = 0x15;
constexpr unsigned relayed = 0x16, requested_transport = 0x19;

struct attributes
{
    view realm_value, nonce_value, peer, data, relay;
    unsigned error = 0, seconds = 0;
    bool verified = false;
};

bool frame(view packet)
{
    return packet.size() >= 20 && packet.size() % 4 == 0 && get(packet, 2) == packet.size() - 20
           && get(packet, 4, 4) == cookie;
}

// Only consume attributes covered by MESSAGE-INTEGRITY. A server can
// omit FINGERPRINT, but if present it must be the final attribute.
std::optional<attributes> parse(view packet, view key)
{
    attributes out;
    for (std::size_t i = 20; i < packet.size();)
    {
        auto type = get(packet, i);
        auto n = get(packet, i + 2);
        if (n > packet.size() - i - 4)
        {
            return {};
        }
        auto value = packet.substr(i + 4, n);
        if (type == fingerprint)
        {
            if (n != 4 || i + 8 != packet.size() || get(value, 0, 4) != crc(packet.substr(0, i)))
            {
                return {};
            }
            break;
        }
        if (out.verified)
        {
            return {};
        }
        switch (type)
        {
            case integrity:
            {
                if (key.empty() || n != 20)
                {
                    return {};
                }
                std::string prefix(packet.substr(0, i));
                length(prefix, 24);
                if (!crypto::legacy::verify_hmac_sha1(as_bytes(key), as_bytes(prefix), as_bytes(value), 20))
                {
                    return {};
                }
                out.verified = true;
                break;
            }
            case error_code:
                if (n < 4)
                {
                    return {};
                }
                out.error = (get(value, 2, 1) & 7) * 100 + get(value, 3, 1);
                break;
            case lifetime:
                if (n != 4)
                {
                    return {};
                }
                out.seconds = get(value, 0, 4);
                break;
            case realm:
                out.realm_value = value;
                break;
            case nonce:
                out.nonce_value = value;
                break;
            case relayed:
                out.relay = value;
                break;
            case peer_address:
                if (out.peer.data())
                {
                    return {};
                }
                out.peer = value;
                break;
            case data_attr:
                if (out.data.data())
                {
                    return {};
                }
                out.data = value;
                break;
            default:
                break;
        }
        i += 4 + ((n + 3) & ~3u);
    }
    return out;
}

bool printable(view value)
{
    return !value.empty() && value.size() <= 127
           && std::ranges::all_of(value, [](unsigned char c) { return c >= 32 && c <= 126; });
}
} // namespace

namespace detail
{
turn_path::turn_path(turn_server config)
    : server(std::move(config.endpoint))
    , user_(std::move(config.username))
    , password_(std::move(config.password))
{
    if (!printable(user_) || !printable(password_) || user_.find(':') != std::string::npos)
    {
        throw std::invalid_argument("TURN needs printable ASCII credentials");
    }
    auto parsed = net::parse_socket_address(server.address, server.port, server.family, server.scope_id);
    server = net::socket_endpoint<udp::endpoint>(parsed.data(), parsed.length);
    if (server.family != address_family::ipv4 || !server.port || server.address == "0.0.0.0")
    {
        throw std::invalid_argument("TURN needs an IPv4 server");
    }
}

std::string turn_path::request(unsigned method, view id, bool remove) const
{
    auto result = header(method, id);
    if (method == allocate_method)
    {
        attribute(result, requested_transport, view("\x11\0\0\0", 4));
    }
    if (method == create_permission)
    {
        for (const auto& peer : peers)
        {
            attribute(result, peer_address, xor_address(peer, result));
        }
    }
    if (remove)
    {
        attribute(result, lifetime, view("\0\0\0\0", 4));
    }
    if (key_.empty())
    {
        length(result, 0);
    }
    else
    {
        attribute(result, username, user_);
        attribute(result, realm, realm_);
        attribute(result, nonce, nonce_);
        finish(result, key_);
    }
    return result;
}

void turn_path::begin(unsigned method)
{
    method_ = method;
    id_ = random_id(12);
    packet_ = request(method, id_);
    started_ = deadline::clock::now();
    retry_ = deadline(started_);
    retries_ = 0;
}

void turn_path::response(view packet)
{
    if (!method_ || packet.substr(8, 12) != id_)
    {
        return;
    }
    auto type = get(packet, 0);
    if (type != (method_ | 0x100) && type != (method_ | 0x110))
    {
        return;
    }
    auto attrs = parse(packet, key_);
    if (!attrs)
    {
        return;
    }
    if (type == (method_ | 0x110))
    {
        const bool initial = key_.empty() && attrs->error == 401;
        if (!initial && !attrs->verified)
        {
            return;
        }
        if ((!initial && attrs->error != 438) || ++challenges_ > 2 || attrs->nonce_value.empty()
            || attrs->nonce_value.size() > 763 || (initial && !printable(attrs->realm_value)))
        {
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "TURN refusal " + std::to_string(attrs->error)
            );
        }
        if (initial)
        {
            realm_ = attrs->realm_value;
            key_ = as_string_view(crypto::legacy::md5(as_bytes(user_ + ":" + realm_ + ":" + password_)));
            password_.clear();
        }
        nonce_ = attrs->nonce_value;
        begin(method_);
        return;
    }
    if (!attrs->verified || attrs->error)
    {
        return;
    }
    if (method_ == allocate_method)
    {
        auto address = peer_mapping(attrs->relay, id_);
        if (!address || address->family != address_family::ipv4)
        {
            return;
        }
        relay = *address;
    }
    if (method_ == create_permission)
    {
        permission_end_ = deadline(started_ + 300s);
        permit_again_ = deadline(started_ + 240s);
    }
    else
    {
        if (!attrs->seconds)
        {
            throw std::runtime_error("TURN allocation expired");
        }
        auto ttl = std::chrono::seconds(std::min(3600u, attrs->seconds));
        expires_ = deadline(started_ + ttl);
        renew_ = deadline(started_ + std::chrono::duration_cast<std::chrono::milliseconds>(ttl) / 2);
    }
    method_ = challenges_ = 0;
}

bool turn_path::valid() const noexcept
{
    return !expires_.expired() && !permission_end_.expired();
}

task<void> turn_path::submit(udp::socket& socket)
{
    if (retries_ >= 7 || !valid())
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "TURN transaction");
    }
    retry_ = deadline::after(std::min(500ms * (1 << retries_++), 4000ms));
    co_await socket.send_to(as_bytes(packet_), server);
}

task<void> turn_path::transact(udp::socket& socket, deadline limit)
{
    std::array<std::byte, 4096> buffer{};
    const auto parent = co_await this_task::cancellation();
    while (method_ && !limit.expired())
    {
        if (retry_.expired())
        {
            co_await with_deadline(limit, submit(socket));
        }
        auto wake = earlier(retry_, limit);
        try
        {
            auto msg = co_await with_deadline(wake, socket.receive_from(buffer));
            if (msg.truncated || msg.sender.address != server.address || msg.sender.port != server.port
                || msg.sender.scope_id)
            {
                continue;
            }
            auto packet = as_string_view(std::span(buffer).first(msg.size));
            if (frame(packet))
            {
                response(packet);
            }
        }
        catch (const std::system_error& e)
        {
            parent.throw_if_cancelled();
            if (e.code() != std::errc::timed_out || !wake.expired())
            {
                throw;
            }
        }
    }
    if (method_ || !valid())
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "TURN transaction");
    }
}

task<void> turn_path::allocate(udp::socket& socket, deadline limit)
{
    begin(allocate_method);
    co_await transact(socket, limit);
}

task<void> turn_path::permit(udp::socket& socket, deadline limit)
{
    begin(create_permission);
    co_await transact(socket, limit);
}

task<deadline> turn_path::maintain(udp::socket& socket)
{
    if (!valid())
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "TURN expired");
    }
    if (!method_)
    {
        if (renew_.expired())
        {
            begin(refresh);
        }
        else if (permit_again_.expired())
        {
            begin(create_permission);
        }
        else
        {
            co_return earlier(renew_, permit_again_);
        }
    }
    if (retry_.expired())
    {
        co_await submit(socket);
    }
    co_return earlier(retry_, earlier(expires_, permission_end_));
}

std::string turn_path::wrap(const udp::endpoint& peer, view data) const
{
    if (data.size() > 65468)
    {
        throw std::length_error("TURN datagram too large");
    }
    auto packet = header(send_indication, random_id(12));
    attribute(packet, peer_address, xor_address(peer, packet));
    attribute(packet, data_attr, data);
    length(packet, 0);
    return packet;
}

bool turn_path::unwrap(udp::endpoint& sender, view& packet)
{
    if (sender.address != server.address || sender.port != server.port || sender.scope_id || !frame(packet))
    {
        return false;
    }
    if (get(packet, 0) != data_indication)
    {
        response(packet);
        return false;
    }
    auto attrs = parse(packet, {});
    if (!attrs || !attrs->data.data())
    {
        return false;
    }
    auto peer = peer_mapping(attrs->peer, packet.substr(8, 12));
    if (!peer || !std::ranges::any_of(peers, [&](const auto& p) { return peer->address == p.address; }))
    {
        return false;
    }
    sender = *peer;
    packet = attrs->data;
    return true;
}

task<void> turn_path::release(udp::socket& socket)
{
    const auto packet = request(refresh, random_id(12), true);
    const auto parent = co_await this_task::cancellation();
    try
    {
        co_await with_deadline(deadline::after(250ms), socket.send_to(as_bytes(packet), server));
    }
    catch (const std::system_error&)
    {
        parent.throw_if_cancelled();
    }
}
} // namespace detail

turn_allocation::turn_allocation(udp::socket socket, std::shared_ptr<detail::turn_path> path)
    : socket_(std::move(socket))
    , path_(std::move(path))
    , local_{make_credentials(), {{"r", path_->relay.address, "relay", {}, 16777215, path_->relay.port}}}
{
}

void turn_allocation::prefer_for_restart()
{
    if (!path_)
    {
        throw std::logic_error("TURN allocation is no longer active");
    }
    // A peer may keep its old writable pair during a restart. Use a type
    // preference above srflx (100) but below prflx (110) and host (126).
    local_.candidates.front().priority = (105u << 24) | 0x00ffffffu;
}

task<void> turn_allocation::release()
{
    if (path_)
    {
        co_await path_->release(socket_);
        socket_.close();
        path_.reset();
    }
}

task<turn_allocation> allocate_turn(udp::socket socket, turn_server server, std::chrono::milliseconds timeout)
{
    auto path = std::make_shared<detail::turn_path>(std::move(server));
    co_await path->allocate(socket, detail::limit(timeout));
    co_return turn_allocation(std::move(socket), std::move(path));
}
} // namespace pace::p2p
