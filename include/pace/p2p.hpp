#pragma once
#ifdef PACE_HAS_P2P
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pace::p2p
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

/// A single ICE generation, exchanged over application-authenticated signaling.
struct description
{
    credentials ice;
    std::vector<candidate> candidates;
};

struct selected_pair
{
    candidate local, remote;
    ice_role role{};
    std::size_t checks_sent = 0;
    std::size_t retransmissions = 0;
};

/// One unauthenticated STUN Binding discovery on an application-owned UDP socket.
/// Send request() to server() on the socket being measured. Only its single reader
/// calls consume(). Retransmit the same bytes while pending, refresh with a new object.
class binding_transaction
{
public:
    explicit binding_transaction(
        const udp::endpoint& server,
        std::chrono::milliseconds timeout = std::chrono::seconds(2)
    );

    [[nodiscard]] const udp::endpoint& server() const noexcept
    {
        return server_;
    }

    [[nodiscard]] std::string_view request() const noexcept
    {
        return request_;
    }

    [[nodiscard]] deadline expires() const noexcept
    {
        return expires_;
    }

    [[nodiscard]] bool pending() const noexcept
    {
        return !done_ && !expires_.expired();
    }

    void cancel() noexcept
    {
        done_ = true;
    }

    /// True exactly once for a matching success. Pass a complete datagram.
    /// False leaves the datagram available for other protocols.
    [[nodiscard]] bool consume(const udp::endpoint& sender, std::string_view packet);

    [[nodiscard]] const std::optional<udp::endpoint>& mapped() const noexcept
    {
        return mapped_;
    }

private:
    udp::endpoint server_;
    deadline expires_;
    std::string request_;
    std::optional<udp::endpoint> mapped_;
    bool done_ = false;
};

/// Gather the host of a concretely bound socket and distinct mappings from up to
/// eight numeric STUN servers. Missing replies leave the host usable.
/// Supply a fresh generation if credentials were already sent before gathering.
[[nodiscard]] task<description> gather(
    udp::socket& socket,
    std::vector<udp::endpoint> servers = {},
    std::chrono::milliseconds timeout = std::chrono::seconds(2),
    std::optional<credentials> generation = std::nullopt
);

/// Synchronous per-generation filter of canonical numeric remote IPs and ports.
/// Keep decisions stable during checks. False silently drops that destination.
/// When a completed checklist has only denied pairs, checks fail with permission_denied.
using endpoint_policy = std::function<bool(const udp::endpoint&)>;

/// Check authorized numeric UDP candidates and perform regular nomination.
/// Keep the same socket from gather through application traffic. No relay,
/// encryption or background receiver is installed. One reader owns it at a time.
[[nodiscard]] task<selected_pair> connect(
    udp::socket& socket,
    description local,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
[[nodiscard]] task<selected_pair> connect(
    udp::socket& socket,
    description local,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout,
    endpoint_policy allow_peer
);

class udp_session;

namespace detail
{
class turn_path;
} // namespace detail

/// One component, one direct IPv4 socket and an independent TURN/UDP
/// allocation. The controlling peer gives direct pairs a head start.
struct ice_options
{
    std::chrono::milliseconds relay_delay{500};
    std::chrono::milliseconds timeout{8000};
};

struct turn_server
{
    udp::endpoint endpoint;
    std::string username, password;
};

/// Move-only IPv4 TURN/UDP allocation on a dedicated socket. Signal local()
/// and consume promptly with open_turn(), or release before abandoning.
class turn_allocation
{
public:
    [[nodiscard]] const description& local() const noexcept
    {
        return local_;
    }

    /// Before signaling a relay-only ICE restart, prefer the replacement
    /// candidate over an existing server-reflexive path. Idempotent.
    void prefer_for_restart();

    [[nodiscard]] task<void> release();

private:
    friend task<turn_allocation> allocate_turn(udp::socket, turn_server, std::chrono::milliseconds);
    friend task<udp_session> open_turn(
        turn_allocation,
        description,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    friend task<udp_session> open_ice(
        udp::socket,
        description,
        turn_allocation,
        description,
        ice_role,
        ice_options,
        endpoint_policy
    );
    turn_allocation(udp::socket, std::shared_ptr<detail::turn_path>);
    udp::socket socket_;
    std::shared_ptr<detail::turn_path> path_;
    description local_;
};

/// Long-term credentials on an explicitly authorized numeric IPv4 server.
[[nodiscard]] task<turn_allocation> allocate_turn(
    udp::socket socket,
    turn_server server,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);

/// Force relay. Only supply authorized, numeric IPv4 peer candidates.
/// Permissions are IP-scoped. ICE still verifies and pins the selected port.
[[nodiscard]] task<udp_session> open_turn(
    turn_allocation allocation,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
[[nodiscard]] task<udp_session> open_turn(
    turn_allocation allocation,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout,
    endpoint_policy allow_peer
);

/// Append the allocation's relay candidate under the direct generation's
/// credentials. Signal this combined description, then use it with open_ice.
[[nodiscard]] description with_relay(description direct, const turn_allocation& allocation);

/// Check both local paths under one tie-breaker and one regular nomination.
/// The controlled end follows its peer's selection. Release an unused relay
/// and close the other socket. Supply only authorized remote candidates.
[[nodiscard]] task<udp_session> open_ice(
    udp::socket direct,
    description local,
    turn_allocation allocation,
    description remote,
    ice_role role,
    ice_options options = {}
);
[[nodiscard]] task<udp_session> open_ice(
    udp::socket direct,
    description local,
    turn_allocation allocation,
    description remote,
    ice_role role,
    ice_options options,
    endpoint_policy allow_peer
);

/// Incremental, application-authorized remote candidates for one generation.
/// Use on one io_context. The feed must outlive one connect() or open_udp()
/// attempt. Completion, cancellation and errors all seal it.
class remote_candidates
{
public:
    explicit remote_candidates(credentials ice);
    ~remote_candidates() = default;
    remote_candidates(const remote_candidates&) = delete;
    remote_candidates& operator=(const remote_candidates&) = delete;

    /// Reject unsupported, duplicate or post-completion candidates with false.
    /// Invalid numeric addresses, generations and excess candidates throw.
    bool add(candidate value);
    void finish() noexcept;

    [[nodiscard]] bool complete() const noexcept
    {
        return complete_;
    }

    [[nodiscard]] const credentials& ice() const noexcept
    {
        return remote_.ice;
    }

private:
    friend task<selected_pair> connect(
        udp::socket&,
        description,
        remote_candidates&,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    friend task<udp_session> open_udp(
        udp::socket,
        description,
        remote_candidates&,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    description remote_;
    cancellation_source changed_;
    bool complete_ = false, started_ = false;
};

/// Can start before the first candidate arrives. finish() with no usable
/// candidate fails immediately. Successful nomination also seals the feed.
[[nodiscard]] task<selected_pair> connect(
    udp::socket& socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
[[nodiscard]] task<selected_pair> connect(
    udp::socket& socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    std::chrono::milliseconds timeout,
    endpoint_policy allow_peer
);

struct session_stats
{
    std::size_t consent_requests = 0, consent_responses = 0, dropped_datagrams = 0;
};

/// An optional single-context owner for a nominated UDP socket. Payloads
/// are plain datagrams. STUN frames are reserved and never reach receive().
class udp_session
{
public:
    udp_session(udp_session&&) noexcept;
    ~udp_session();

    /// Spawn once in the application's task group. Handles both incoming
    /// packets and consent timers. On failure or cancellation the session
    /// attempts bounded TURN deletion before closing.
    /// Do not move/destroy the session until all operations have unwound.
    [[nodiscard]] task<void> run();
    /// Borrows the buffer. Checks consent again at actual send time.
    [[nodiscard]] task<void> send(std::span<const std::byte> payload);
    /// A queue of 32 datagrams drops new arrivals on overflow. Empty optional
    /// means closed and drained. An empty vector is a real datagram.
    [[nodiscard]] task<std::optional<std::vector<std::byte>>> receive();
    [[nodiscard]] const selected_pair& pair() const noexcept;
    /// Check that signaling describes this pair's ICE generation without exporting its credentials.
    [[nodiscard]] bool matches_generation(const credentials& local, const credentials& remote) const noexcept;
    [[nodiscard]] session_stats stats() const noexcept;
    [[nodiscard]] bool writable() const noexcept;
    /// Install a fresh nominated session on this context. Keep run(), DTLS and
    /// SCTP alive. Both peers must rotate both credentials. Reacquire pair() after.
    /// Consumes next even on rejection. A rejected fresh relay on the owning
    /// context is released without changing the current path.
    [[nodiscard]] task<void> restart(udp_session next);
    /// Send a best-effort TURN deletion before closing. close() alone is immediate.
    [[nodiscard]] task<void> shutdown();
    void close() noexcept;

private:
    friend task<udp_session> open_udp(
        udp::socket,
        description,
        remote_candidates&,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    friend task<udp_session> open_udp(
        udp::socket,
        description,
        description,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    friend task<udp_session> open_turn(
        turn_allocation,
        description,
        ice_role,
        std::chrono::milliseconds,
        endpoint_policy
    );
    friend task<udp_session> open_ice(
        udp::socket,
        description,
        turn_allocation,
        description,
        ice_role,
        ice_options,
        endpoint_policy
    );
    udp_session(
        udp::socket,
        selected_pair,
        credentials,
        credentials,
        std::string,
        deadline::clock::time_point,
        std::shared_ptr<detail::turn_path> = {}
    );
    struct state;
    std::unique_ptr<state> state_;
};

/// Like connect(), but takes ownership of the socket and enforces UDP consent.
/// Use fresh credentials for every generation, including after expiry.
[[nodiscard]] task<udp_session> open_udp(
    udp::socket socket,
    description local,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
[[nodiscard]] task<udp_session> open_udp(
    udp::socket socket,
    description local,
    description remote,
    ice_role role,
    std::chrono::milliseconds timeout,
    endpoint_policy allow_peer
);
[[nodiscard]] task<udp_session> open_udp(
    udp::socket socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
[[nodiscard]] task<udp_session> open_udp(
    udp::socket socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    std::chrono::milliseconds timeout,
    endpoint_policy allow_peer
);

/// After connect(), the application's UDP reader can resend a lost check or
/// nomination acknowledgement. Returns a packet to send to sender only for a
/// verified Binding request from the selected peer. Does not authenticate payloads.
[[nodiscard]] std::optional<std::string> reply_to_check(
    const selected_pair& pair,
    const credentials& local,
    const credentials& remote,
    const udp::endpoint& sender,
    std::string_view packet
);

/// PACE-to-PACE direct TCP with an explicitly authorized reachable listener.
/// Exchange fresh credentials first. Only the STUN handshake uses length frames.
/// After mutual checks and nomination, the caller owns a plain, unframed TCP stream.
/// No TLS, background reader, simultaneous open or TCP candidate SDP negotiation.
[[nodiscard]] task<tcp::stream> dial_tcp(
    tcp::endpoint peer,
    credentials local,
    credentials remote,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);

/// Accept and authenticate one connection. A failed handshake closes only that
/// stream. The listener stays available to accept the next peer.
[[nodiscard]] task<tcp::stream> accept_tcp(
    tcp::listener& listener,
    credentials local,
    credentials remote,
    std::chrono::milliseconds timeout = std::chrono::seconds(8)
);
} // namespace pace::p2p
#endif
