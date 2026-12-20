#pragma once
#ifdef PACE_HAS_WEBRTC
#include <pace/crypto/certificates.hpp>
#include <pace/p2p.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pace::webrtc
{
using p2p::allocate_turn;
using p2p::binding_transaction;
using p2p::candidate;
using p2p::check_pair;
using p2p::connect;
using p2p::credentials;
using p2p::endpoint_policy;
using p2p::gather;
using p2p::ice_options;
using p2p::ice_role;
using p2p::make_credentials;
using p2p::open_ice;
using p2p::open_turn;
using p2p::open_udp;
using p2p::remote_candidates;
using p2p::turn_allocation;
using p2p::turn_server;
using p2p::udp_session;
using p2p::with_relay;

/// One active application m-line, with a SHA-256 certificate fingerprint.
struct data_description
{
    credentials ice;
    std::string mid, fingerprint, setup;
    std::uint16_t sctp_port = 0;
    std::uint64_t max_message_size = 65536;
    bool trickle = false;
    /// Local SDP origin. Keep a nonzero ID and increment the version on restart.
    /// Zero ID chooses a fresh random origin when formatting.
    std::uint64_t session_id = 0, session_version = 1;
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

/// Resolve a single-label .local host candidate on an explicitly chosen local
/// interface, without unicast DNS. The interface port is ignored. For IPv6,
/// supply the interface index in scope_id. Timeout returns an empty optional.
/// Authorize the resulting numeric destination before adding it to an ICE feed.
[[nodiscard]] task<std::optional<candidate>> resolve_mdns(
    candidate value,
    udp::endpoint interface_address,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(1500)
);

/// SHA-256 SDP fingerprint over the DER leaf certificate. Comparing this
/// against an authenticated description alone does not verify key ownership.
[[nodiscard]] std::string certificate_fingerprint(std::span<const std::byte> leaf_der);
[[nodiscard]] bool matches_fingerprint(const data_description& peer, std::span<const std::byte> leaf_der);

/// Passive DTLS 1.2 first-flight inspection only. No keys or application data.
struct dtls_client_hello
{
    std::vector<std::uint16_t> cipher_suites, extensions;
    std::size_t fragments = 0;
};

/// Consume and reassemble the first ClientHello while session.run() handles ICE.
/// Requires the passive DTLS role. This does not complete the handshake.
[[nodiscard]] task<dtls_client_hello> receive_client_hello(
    udp_session& session,
    std::chrono::milliseconds timeout = std::chrono::seconds(5)
);

namespace detail
{
class dtls_engine;
} // namespace detail

/// Authenticated DTLS 1.2 datagrams over a borrowed, nominated ICE session.
/// Keep udp_session::run() alive. Use one reader and one writer on its owning
/// context and do not move either session during an operation. Only receive()
/// processes incoming retransmissions and alerts. Never mix with raw UDP I/O.
class dtls_session
{
public:
    dtls_session(dtls_session&&) noexcept;
    ~dtls_session();

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] const crypto::certificate_chain& peer_certificates() const noexcept;
    /// One application record per datagram. DTLS packets are at most 1200 bytes.
    static constexpr std::size_t max_payload = 1163;
    [[nodiscard]] task<void> send(std::span<const std::byte> payload);
    /// An empty optional indicates closure. No ordering or delivery guarantees.
    [[nodiscard]] task<std::optional<std::vector<std::byte>>> receive();
    /// Send an encrypted close_notify. Does not close the underlying ICE session.
    [[nodiscard]] task<void> close();

private:
    friend task<dtls_session> open_dtls(
        udp_session&,
        std::shared_ptr<const crypto::credentials>,
        data_description,
        data_description,
        std::chrono::milliseconds
    );
    dtls_session(udp_session&, std::unique_ptr<detail::dtls_engine>);
    udp_session* transport_;
    std::unique_ptr<detail::dtls_engine> engine_;
};

/// Use authenticated SDP for this ICE generation. One side offers actpass, the
/// other answers active or passive. Both endpoints must have P-256 identities.
/// Requires exclusive access to UDP application data from the first packet.
[[nodiscard]] task<dtls_session> open_dtls(
    udp_session& session,
    std::shared_ptr<const crypto::credentials> identity,
    data_description local,
    data_description peer,
    std::chrono::milliseconds timeout = std::chrono::seconds(10)
);

namespace detail
{
struct association_state;
struct channel_state;
} // namespace detail

using channel_message = std::variant<std::string, std::vector<std::byte>>;

/// DCEP user-message delivery. Choose at most one limit. A zero retry
/// budget sends each fragment once. Lifetime starts at queue admission.
struct data_channel_options
{
    bool ordered = true;
    std::optional<std::uint32_t> max_retransmits{};
    std::optional<std::chrono::milliseconds> max_packet_lifetime{};

    friend bool operator==(const data_channel_options&, const data_channel_options&) = default;
};

struct sctp_stats
{
    std::uint64_t data_sent = 0, data_received = 0, retransmissions = 0;
    std::size_t buffered_bytes = 0, received_bytes = 0, open_channels = 0;
    std::uint64_t abandoned_messages = 0, forward_tsns_sent = 0, forward_tsns_received = 0;
    bool partial_reliability = false;
};

/// One in-band negotiated stream pair. Keep the handle
/// alive during operations. Send borrows the input until queued and waits
/// for space. The association owns retransmission after send returns.
class data_channel
{
public:
    [[nodiscard]] std::uint16_t id() const noexcept;
    [[nodiscard]] std::string_view label() const noexcept;
    [[nodiscard]] std::string_view protocol() const noexcept;
    [[nodiscard]] data_channel_options options() const noexcept;
    [[nodiscard]] task<void> send_text(std::string_view text);
    [[nodiscard]] task<void> send_binary(std::span<const std::byte> bytes);
    /// Drains queued messages before returning nullopt on closure.
    [[nodiscard]] task<std::optional<channel_message>> receive();
    /// Wait for a two-way stream reset. Other streams remain usable.
    [[nodiscard]] task<void> close();

private:
    friend class sctp_association;
    data_channel(std::shared_ptr<detail::association_state>, std::shared_ptr<detail::channel_state>);
    std::shared_ptr<detail::association_state> owner_;
    std::shared_ptr<detail::channel_state> stream_;
};

/// One SCTP association per authenticated DTLS connection. Spawn run() once
/// in a task group on the owning context. The association and the borrowed
/// DTLS session must outlive run(). Do not mix with direct DTLS I/O.
class sctp_association
{
public:
    sctp_association(dtls_session& transport, const data_description& local, const data_description& peer);
    ~sctp_association();
    sctp_association(const sctp_association&) = delete;
    sctp_association& operator=(const sctp_association&) = delete;

    [[nodiscard]] task<void> run();
    /// Wait for association establishment and the peer's DCEP acknowledgement.
    [[nodiscard]] task<data_channel> open(std::string label, std::string protocol = {});
    /// Require the negotiated PR-SCTP extension when a delivery limit is set.
    [[nodiscard]] task<data_channel> open(std::string label, std::string protocol, data_channel_options options);
    [[nodiscard]] task<std::optional<data_channel>> accept();
    [[nodiscard]] std::size_t max_send_size() const noexcept;
    [[nodiscard]] sctp_stats stats() const noexcept;
    /// Stop the pump and discard unsent data. Close channels first to drain.
    void stop() noexcept;

private:
    std::shared_ptr<detail::association_state> state_;
};

/// Single remote ICE generation. Accepts trickle before SDP, with at most 64 distinct UDP candidates.
/// Use on the owning context. Parsing never resolves or connects to an address.
class remote_session
{
public:
    void set_description(std::string_view sdp);
    /// Validate a new remote ICE generation without disturbing the live one.
    /// Commit the returned session only after successful nomination and restart.
    [[nodiscard]] remote_session restart(std::string_view sdp) const;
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
