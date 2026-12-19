#pragma once
#ifdef PACE_HAS_WEBRTC
#include <pace/p2p.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::webrtc
{
using p2p::candidate;
using p2p::check_pair;
using p2p::connect;
using p2p::credentials;
using p2p::gather;
using p2p::ice_role;
using p2p::make_credentials;
using p2p::open_udp;
using p2p::remote_candidates;
using p2p::udp_session;

/// One active application m-line, with a SHA-256 certificate fingerprint.
struct data_description
{
    credentials ice;
    std::string mid, fingerprint, setup;
    std::uint16_t sctp_port = 0;
    std::uint64_t max_message_size = 65536;
    bool trickle = false;
};

/// Encode a single host candidate for a concrete bound address. Supply the SHA-256
/// fingerprint of the local certificate and setup actpass (offer), active or passive (answer).
[[nodiscard]] std::string format_description(const data_description& local, const udp::endpoint& host);

/// Encode all gathered candidates for a single component and ICE generation.
[[nodiscard]] std::string format_gathered(data_description local, const p2p::description& gathered);

/// Advertise Trickle ICE before any candidates are ready. No end marker.
[[nodiscard]] std::string format_trickle(data_description local);

/// Encode a single candidate for incremental signaling, including its ICE ufrag.
[[nodiscard]] std::string format_candidate(const p2p::description& gathered, std::size_t index);

/// Single remote ICE generation. Accepts trickle before SDP, with at most 64 distinct UDP candidates.
/// Use on the owning context. Parsing never resolves or connects to an address.
class remote_session
{
public:
    void set_description(std::string_view sdp);
    /// Empty input signals end of candidates. Duplicate or non-UDP candidates return false.
    bool add_candidate(std::string_view line);
    void close() noexcept;
    /// Copy the currently signaled ICE generation. Authorize destinations before calling connect().
    [[nodiscard]] p2p::description peer() const;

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

} // namespace pace::webrtc
#endif
