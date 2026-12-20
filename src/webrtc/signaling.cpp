#include <pace/crypto/primitives.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/webrtc.hpp>
#include "net/socket_address.hpp"
#include "p2p/checks.hpp"
#include "webrtc/mdns.hpp"

#include <array>
#include <charconv>
#include <utility>

namespace pace::webrtc
{
namespace
{
void require(bool ok)
{
    if (!ok)
    {
        throw std::invalid_argument("invalid or unsupported WebRTC data description");
    }
}

std::string_view word(std::string_view& line)
{
    const auto token = line.substr(0, line.find(' '));
    require(!token.empty());
    line.remove_prefix(token.size());
    while (line.starts_with(' '))
    {
        line.remove_prefix(1);
    }
    return token;
}

template <class T>
T number(std::string_view value)
{
    T result{};
    require(!value.empty());
    const auto* const begin = value.data();
    const auto* const end = begin + value.size();
    const auto [last, error] = std::from_chars(begin, end, result);
    require(error == std::errc{} && last == end);
    return result;
}

bool printable(std::string_view line)
{
    return line.size() <= 2048 && std::ranges::all_of(line, [](unsigned char c) { return c >= 32 && c < 127; });
}

void assign(std::string& target, std::string_view value)
{
    require(target.empty() && !value.empty() && value.find(' ') == std::string_view::npos);
    target = value;
}

} // namespace

bool detail::mdns_name(std::string_view address)
{
    if (address.size() > 69 || address.size() < 7 || !ascii::iequals(address.substr(address.size() - 6), ".local"))
    {
        return false;
    }
    const auto label = address.substr(0, address.size() - 6);
    return !label.starts_with('-') && !label.ends_with('-')
           && std::ranges::all_of(
               label,
               [](char c) { return c == '-' || (p2p::detail::ice_char(c) && c != '+' && c != '/'); }
           );
}

std::string format_description(const data_description& local, const udp::endpoint& host)
{
    const p2p::description gathered{local.ice, {{"1", host.address, "host", {}, 2130706431, host.port}}};
    require(!host.scope_id);
    (void)net::parse_socket_address(host.address, host.port, host.family);
    return format_gathered(local, gathered);
}

namespace
{
std::string media_section(const data_description& local)
{
    p2p::detail::validate(local.ice);
    require(printable(local.mid) && local.mid.size() <= 64 && printable(local.setup) && printable(local.fingerprint));
    auto id = local.session_id;
    if (!id)
    {
        crypto::random_bytes(std::as_writable_bytes(std::span(&id, 1)));
        id >>= 1;
    }
    auto result = "v=0\r\no=- " + std::to_string(id) + " " + std::to_string(local.session_version)
                  + " IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE " + local.mid
                  + "\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\na=mid:" + local.mid
                  + "\r\na=ice-ufrag:" + local.ice.ufrag + "\r\na=ice-pwd:" + local.ice.password
                  + "\r\na=fingerprint:sha-256 " + local.fingerprint + "\r\na=setup:" + local.setup
                  + "\r\na=sctp-port:" + std::to_string(local.sctp_port)
                  + "\r\na=max-message-size:" + std::to_string(local.max_message_size) + "\r\n";
    if (local.trickle)
    {
        result += "a=ice-options:trickle\r\n";
    }
    return result;
}

udp::endpoint base_endpoint(const p2p::description& gathered)
{
    require(
        !gathered.candidates.empty() && gathered.candidates.size() <= 64
        && (gathered.candidates.front().type == "host"
            || (gathered.candidates.size() == 1 && gathered.candidates.front().type == "relay"))
    );
    const udp::endpoint host{gathered.candidates.front().address, gathered.candidates.front().port};
    require(host.port != 0);
    const auto address = net::parse_socket_address(host.address, host.port, host.family);
    const auto endpoint = net::socket_endpoint<udp::endpoint>(address.data(), address.length);
    require(endpoint.address != "0.0.0.0" && endpoint.address != "::");
    return endpoint;
}

std::string encode_candidate(const candidate& item, const udp::endpoint& endpoint, const credentials& ice)
{
    require(item.priority && item.priority <= 0x7fffffff && (item.ufrag.empty() || item.ufrag == ice.ufrag));
    require(
        (item.type == "host" || item.type == "srflx" || item.type == "relay") && !item.foundation.empty()
        && item.foundation.size() <= 32 && std::ranges::all_of(item.foundation, p2p::detail::ice_char)
    );
    const auto parsed = net::parse_socket_address(item.address, item.port, endpoint.family);
    const auto target = net::socket_endpoint<udp::endpoint>(parsed.data(), parsed.length);
    require(target.port && target.address != "0.0.0.0" && target.address != "::");
    auto result = "candidate:" + item.foundation + " 1 UDP " + std::to_string(item.priority) + " " + target.address
                  + " " + std::to_string(target.port) + " typ " + item.type;
    if (item.type == "relay")
    {
        result += " raddr 0.0.0.0 rport 0";
    }
    else if (item.type == "srflx")
    {
        result += " raddr " + endpoint.address + " rport " + std::to_string(endpoint.port);
    }
    return result;
}
} // namespace

std::string format_trickle(data_description local)
{
    local.trickle = true;
    auto result = media_section(local);
    remote_session{}.set_description(result);
    return result;
}

std::string format_candidate(const p2p::description& gathered, std::size_t index)
{
    p2p::detail::validate(gathered.ice);
    const auto base = base_endpoint(gathered);
    require(index < gathered.candidates.size());
    return encode_candidate(gathered.candidates[index], base, gathered.ice) + " ufrag " + gathered.ice.ufrag;
}

std::string format_gathered(data_description local, const p2p::description& gathered)
{
    local.ice = gathered.ice;
    auto result = media_section(local);
    const auto base = base_endpoint(gathered);
    for (const auto& item : gathered.candidates)
    {
        result += "a=" + encode_candidate(item, base, gathered.ice) + "\r\n";
    }
    result += "a=end-of-candidates\r\n";
    // Apply the same token, fingerprint and media validation on both paths.
    remote_session{}.set_description(result);
    return result;
}

bool remote_session::add_candidate(std::string_view line)
{
    if (closed_)
    {
        throw std::logic_error("closed ICE generation");
    }
    require(printable(line));
    if (line.starts_with("a="))
    {
        line.remove_prefix(2);
    }
    if (line.empty() || line == "end-of-candidates")
    {
        return !std::exchange(complete_, true);
    }
    require(line.starts_with("candidate:"));
    line.remove_prefix(10);
    candidate value;
    value.foundation = word(line);
    require(value.foundation.size() <= 32 && std::ranges::all_of(value.foundation, p2p::detail::ice_char));
    require(word(line) == "1");
    const auto transport = word(line);
    if (ascii::iequals(transport, "tcp"))
    {
        return false;
    }
    require(ascii::iequals(transport, "udp"));
    value.priority = number<std::uint32_t>(word(line));
    value.address = word(line);
    value.port = number<std::uint16_t>(word(line));
    require(value.port && value.priority && value.priority <= 0x7fffffff && word(line) == "typ");
    value.type = word(line);
    require(value.type == "host" || value.type == "srflx" || value.type == "prflx" || value.type == "relay");
    if (detail::mdns_name(value.address))
    {
        require(value.type == "host");
        value.address = ascii::to_lower(std::move(value.address));
    }
    else
    {
        const auto parsed = net::parse_socket_address(value.address, value.port);
        value.address = net::socket_endpoint<udp::endpoint>(parsed.data(), parsed.length).address;
    }
    while (!line.empty())
    {
        const auto key = word(line);
        const auto data = word(line);
        if (key == "ufrag")
        {
            require(data.size() >= 4 && data.size() <= 256 && std::ranges::all_of(data, p2p::detail::ice_char));
            assign(value.ufrag, data);
        }
    }
    require(!description_ || value.ufrag.empty() || value.ufrag == description_->ice.ufrag);
    for (const auto& other : candidates_)
    {
        if (other.address == value.address && other.port == value.port && other.type == value.type)
        {
            require(other.ufrag.empty() || value.ufrag.empty() || value.ufrag == other.ufrag);
            return false;
        }
    }
    require(!complete_ && candidates_.size() < 64);
    candidates_.push_back(std::move(value));
    return true;
}

void remote_session::set_description(std::string_view sdp)
{
    if (closed_ || description_)
    {
        throw std::logic_error("use restart for a new ICE generation");
    }
    require(sdp.size() <= 65536);
    // Commit only after validating all in-band and early candidates against the same generation.
    auto next = *this;
    next.complete_ = false;
    data_description data;
    bool media = false;
    bool size_seen = false;
    bool first = true;
    while (!sdp.empty())
    {
        const auto end = sdp.find('\n');
        auto line = sdp.substr(0, end);
        sdp.remove_prefix(end == std::string_view::npos ? sdp.size() : end + 1);
        if (line.ends_with('\r'))
        {
            line.remove_suffix(1);
        }
        require(printable(line) && line.size() >= 2 && line[1] == '=');
        if (first)
        {
            require(line == "v=0");
            first = false;
            continue;
        }
        if (line.starts_with("m="))
        {
            require(!media && word(line) == "m=application" && number<std::uint16_t>(word(line)) != 0);
            require(word(line) == "UDP/DTLS/SCTP" && line == "webrtc-datachannel");
            media = true;
        }
        else if (line.starts_with("a=ice-options:"))
        {
            line.remove_prefix(14);
            while (!line.empty())
            {
                data.trickle |= ascii::iequals(word(line), "trickle");
            }
        }
        else if (line.starts_with("a=ice-ufrag:"))
        {
            assign(data.ice.ufrag, line.substr(12));
        }
        else if (line.starts_with("a=ice-pwd:"))
        {
            assign(data.ice.password, line.substr(10));
        }
        else if (line.starts_with("a=mid:"))
        {
            require(media);
            assign(data.mid, line.substr(6));
        }
        else if (line.starts_with("a=setup:"))
        {
            assign(data.setup, line.substr(8));
            require(data.setup == "active" || data.setup == "passive" || data.setup == "actpass");
        }
        else if (line.starts_with("a=fingerprint:"))
        {
            line.remove_prefix(14);
            // Some peers advertise SHA-384 and SHA-512 as well. Still require exactly one SHA-256.
            if (!ascii::iequals(word(line), "sha-256"))
            {
                continue;
            }
            require(line.size() == 95);
            for (std::size_t i = 0; i < line.size(); ++i)
            {
                require(
                    i % 3 == 2 ? line[i] == ':'
                               : std::string_view("0123456789abcdefABCDEF").find(line[i]) != std::string_view::npos
                );
            }
            assign(data.fingerprint, line);
        }
        else if (line.starts_with("a=sctp-port:"))
        {
            require(media && !data.sctp_port);
            data.sctp_port = number<std::uint16_t>(line.substr(12));
            require(data.sctp_port != 0);
        }
        else if (line.starts_with("a=max-message-size:"))
        {
            require(media && !std::exchange(size_seen, true));
            data.max_message_size = number<std::uint64_t>(line.substr(19));
        }
        else if (line.starts_with("a=candidate:") || line == "a=end-of-candidates")
        {
            require(media);
            next.add_candidate(line);
        }
    }
    p2p::detail::validate(data.ice);
    require(media && data.sctp_port && !data.mid.empty() && !data.setup.empty() && !data.fingerprint.empty());
    for (const auto& item : next.candidates_)
    {
        require(item.ufrag.empty() || item.ufrag == data.ice.ufrag);
    }
    next.description_ = std::move(data);
    next.complete_ |= complete_;
    *this = std::move(next);
}

remote_session remote_session::restart(std::string_view sdp) const
{
    if (!description_)
    {
        throw std::logic_error("restart requires an existing description");
    }
    remote_session next;
    next.set_description(sdp);
    const auto& a = *description_;
    if (!next.description_)
    {
        throw std::logic_error("missing restart description");
    }
    const auto& b = *next.description_;
    require(
        a.ice.ufrag != b.ice.ufrag && a.ice.password != b.ice.password && a.mid == b.mid
        && a.fingerprint == b.fingerprint && a.setup == b.setup && a.sctp_port == b.sctp_port
        && a.max_message_size == b.max_message_size
    );
    return next;
}

p2p::description remote_session::peer() const
{
    if (!description_)
    {
        throw std::logic_error("missing remote description");
    }
    return {description_->ice, candidates_};
}

void remote_session::close() noexcept
{
    description_.reset();
    candidates_.clear();
    complete_ = closed_ = true;
}
} // namespace pace::webrtc
