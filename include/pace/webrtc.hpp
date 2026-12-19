#pragma once
#ifdef PACE_HAS_WEBRTC
#include <pace/net/udp.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::webrtc
{
struct credentials
{
    std::string ufrag, password;
};

/// Fresh short-term credentials for one ICE generation. Exchange over authenticated signaling.
[[nodiscard]] credentials make_credentials();

struct candidate
{
    std::string foundation, address, type, ufrag;
    std::uint32_t priority = 0;
    std::uint16_t port = 0;

    bool operator==(const candidate&) const = default;
};

/// One active application m-line, with a SHA-256 certificate fingerprint.
struct data_description
{
    credentials ice;
    std::string mid, fingerprint, setup;
    std::uint16_t sctp_port = 0;
    std::uint64_t max_message_size = 65536;
};

/// Encode a single host candidate for a concrete bound address. Supply the SHA-256
/// fingerprint of the local certificate and setup actpass (offer), active or passive (answer).
[[nodiscard]] std::string format_description(const data_description& local, const udp::endpoint& host);

/// Single remote ICE generation. Accepts trickle before SDP, with at most 64 distinct UDP candidates.
/// Use on the owning context. Parsing never resolves or connects to an address.
class remote_session
{
public:
    void set_description(std::string_view sdp);
    /// Empty input signals end of candidates. Duplicate or non-UDP candidates return false.
    bool add_candidate(std::string_view line);
    void close() noexcept;

    [[nodiscard]] const std::optional<data_description>& description() const noexcept
    {
        return description_;
    }

    [[nodiscard]] const std::vector<candidate>& candidates() const noexcept
    {
        return candidates_;
    }

    [[nodiscard]] bool complete() const noexcept
    {
        return complete_;
    }

    [[nodiscard]] bool closed() const noexcept
    {
        return closed_;
    }

private:
    std::optional<data_description> description_;
    std::vector<candidate> candidates_;
    bool complete_ = false, closed_ = false;
};

enum class ice_role
{
    controlling,
    controlled
};

/// Check one explicitly authorized numeric UDP peer using authenticated STUN Binding.
/// Both peers run this on exclusively borrowed bound sockets with opposite roles.
/// Returns the local endpoint as observed by the peer. Does not nominate a pair or start DTLS.
[[nodiscard]] task<udp::endpoint> check_pair(
    udp::socket& socket,
    udp::endpoint peer,
    credentials local,
    credentials remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(3)
);
} // namespace pace::webrtc
#endif
