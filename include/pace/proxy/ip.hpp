#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pace::proxy
{
/// An IPv4 or IPv6 address with a prefix length, as CONNECT-IP (RFC 9484) assigns and requests them.
struct ip_prefix
{
    /// 4 or 6.
    std::uint8_t version = 4;
    /// The address in network byte order; IPv4 uses the first four bytes and leaves the rest zero.
    std::array<std::uint8_t, 16> address{};
    /// 0 to 32 (IPv4) or 0 to 128 (IPv6).
    std::uint8_t length = 32;

    /// Parses "192.0.2.0/24", "2001:db8::/32" or a bare address (a full-length prefix). Empty for malformed text,
    /// a length out of range, or address bits beyond the prefix length that are not zero.
    [[nodiscard]] static std::optional<ip_prefix> parse(std::string_view text);
    /// The text form "address/length".
    [[nodiscard]] std::string to_string() const;
    /// Whether `candidate` (4 or 16 bytes, of the same version) lies in this prefix.
    [[nodiscard]] bool contains(std::span<const std::uint8_t> candidate) const noexcept;

    bool operator==(const ip_prefix&) const = default;
};

/// An inclusive range of addresses that a peer can reach (a ROUTE_ADVERTISEMENT entry), for one IP protocol or all.
struct ip_route
{
    /// 4 or 6.
    std::uint8_t version = 4;
    /// The first and last address of the range, in network byte order; IPv4 uses the first four bytes.
    std::array<std::uint8_t, 16> start{}, end{};
    /// The IP protocol (next header) the route is for; 0 means every protocol.
    std::uint8_t protocol = 0;

    /// The range that `prefix` covers.
    [[nodiscard]] static ip_route from_prefix(const ip_prefix& prefix, std::uint8_t protocol = 0) noexcept;

    bool operator==(const ip_route&) const = default;
};

/// An address the sender assigns to its peer (an ADDRESS_ASSIGN entry). `request_id` answers the ADDRESS_REQUEST
/// entry with that ID, or is 0 for an unprompted assignment. A rejected request is answered with the all-zero
/// address and the full prefix length.
struct ip_assignment
{
    std::uint64_t request_id = 0;
    ip_prefix prefix{};

    bool operator==(const ip_assignment&) const = default;
};

/// An address the sender asks its peer to assign (an ADDRESS_REQUEST entry). The ID is nonzero and unique for the
/// tunnel; the all-zero address asks for any address of the version, with `prefix.length` as a preference.
struct ip_address_request
{
    std::uint64_t request_id = 0;
    ip_prefix prefix{};

    bool operator==(const ip_address_request&) const = default;
};

/// The scope of a CONNECT-IP request: the URI template's {target} and {ipproto}.
struct ip_scope
{
    /// "*" (any), a DNS name, or an IP address or prefix such as "192.0.2.0/24".
    std::string target = "*";
    /// The one IP protocol the tunnel carries besides ICMP, or empty for any ("*").
    std::optional<std::uint8_t> protocol{};

    bool operator==(const ip_scope&) const = default;
};

/// What ip_tunnel::send() did with a packet.
enum class ip_send_result
{
    /// Handed to the transport; like any IP packet it can still be lost.
    sent,
    /// Dropped locally: the QUIC send queue was full, or a capsule was being written.
    dropped,
    /// Not sent: not a well-formed IPv4 or IPv6 packet, or its addresses or protocol are outside what the
    /// tunnel's assignments, routes and scope allow.
    rejected,
    /// Not sent: larger than max_packet_size(). A router answers its sender with ICMP Packet Too Big.
    too_big
};

/// One CONNECT-IP tunnel (RFC 9484): IP packets in HTTP Datagrams, plus the address assignments and route
/// advertisements both ends exchange in capsules. The same type serves a client (from proxy::chain::connect_ip()) and
/// a proxy (in a connect_ip() handler). It does not create network interfaces; the application moves packets
/// between the tunnel and, for example, a TUN device.
///
/// Packets are checked in both directions. A packet is accepted from the peer only when its source lies in an
/// address this end assigned to the peer or a route the peer advertised, its destination in an address the peer
/// assigned to this end or a route this end advertised, its protocol matches the route (ICMP always does), and, on
/// a proxy, its destination and protocol are inside the request's scope. A proxy counts the client's own routes and
/// assignments only when connect_ip_options::approve_client_routes or approve_client_addresses approves them. A packet
/// that fails is dropped and counted, and the peer gets an ICMP Destination Unreachable (rate-limited, never for ICMP
/// errors). send() applies the same rules from this end's side. Hop limits are left to the application, which forwards
/// the packets.
///
/// One receive() and one send() may be pending at a time. All calls run on the tunnel's context. Move-only; a
/// moved-from tunnel may only be destroyed or assigned to. Destroying an open tunnel closes it.
class ip_tunnel
{
public:
    ip_tunnel(ip_tunnel&&) noexcept;
    ip_tunnel& operator=(ip_tunnel&&) noexcept;
    ~ip_tunnel();
    ip_tunnel(const ip_tunnel&) = delete;
    ip_tunnel& operator=(const ip_tunnel&) = delete;

    /// Sends one IPv4 or IPv6 packet (the whole packet, starting at the version field). See ip_send_result.
    /// Throws std::system_error(connection_aborted) once the tunnel has ended.
    task<ip_send_result> send(std::span<const std::byte> packet);
    /// The next valid packet from the peer, or empty at the end of the tunnel. Capsules that arrive meanwhile update
    /// the assignments and routes. Up to 16 received packets wait; later ones are dropped and counted. A malformed
    /// capsule ends the tunnel, drops the packets still waiting and throws http::protocol_error, from this call and
    /// every later one, even when the connection read the capsule before the call. On an HTTP/3 proxy the reset of the
    /// request stream also cancels the connect_ip() handler, so a call there throws operation_canceled unless it is
    /// shielded (pace::shield).
    task<std::optional<std::vector<std::byte>>> receive();
    /// Waits until the peer next changes the configuration (ADDRESS_ASSIGN, ADDRESS_REQUEST or ROUTE_ADVERTISEMENT
    /// arrives); packets that arrive meanwhile wait for receive(). Throws http::protocol_error when a malformed capsule
    /// ended the tunnel (see receive() for an HTTP/3 proxy), and std::system_error(connection_aborted) when it
    /// otherwise ends first.
    task<void> wait_for_configuration();

    /// Assigns `addresses` to the peer (ADDRESS_ASSIGN), replacing earlier assignments. Throws std::invalid_argument,
    /// changing nothing, for a malformed entry or a request ID above 2^62 - 1.
    task<void> assign(std::vector<ip_assignment> addresses);
    /// Asks the peer for addresses (ADDRESS_REQUEST). Throws std::invalid_argument, using none of the IDs, for an empty
    /// list, an ID of 0, above 2^62 - 1 or used before, or a malformed prefix.
    task<void> request_addresses(std::vector<ip_address_request> requests);
    /// Advertises the routes this end can reach (ROUTE_ADVERTISEMENT), replacing earlier ones. They are sent in the
    /// order RFC 9484 requires. Throws std::invalid_argument for a malformed range, ranges that overlap for the same
    /// protocol, or a protocol-specific range that overlaps an all-protocol one.
    task<void> advertise(std::vector<ip_route> routes);

    /// The addresses the peer assigned to this end (rejections left out).
    [[nodiscard]] const std::vector<ip_assignment>& local_addresses() const noexcept;
    /// The addresses this end assigned to the peer.
    [[nodiscard]] const std::vector<ip_assignment>& peer_addresses() const noexcept;
    /// The routes the peer advertised.
    [[nodiscard]] const std::vector<ip_route>& routes() const noexcept;
    /// The routes this end advertised.
    [[nodiscard]] const std::vector<ip_route>& advertised_routes() const noexcept;
    /// Takes the peer's address requests that arrived since the last call; answer them with assign().
    [[nodiscard]] std::vector<ip_address_request> take_address_requests();

    /// The request's scope.
    [[nodiscard]] const ip_scope& scope() const noexcept;
    /// On a proxy, the identity `authenticate` returned for the caller; otherwise empty.
    [[nodiscard]] const std::string& user() const noexcept;
    /// The largest packet send() accepts now; 0 once the tunnel has ended.
    [[nodiscard]] std::size_t max_packet_size() const;
    /// Packets from the peer dropped because 16 already waited for receive().
    [[nodiscard]] std::uint64_t dropped_incoming() const noexcept;
    /// Packets from the peer dropped because they were malformed or failed the address, route or scope checks.
    [[nodiscard]] std::uint64_t rejected_incoming() const noexcept;
    /// False once the tunnel has ended.
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    /// Ends the tunnel at once (abortive). A client tunnel also closes the connection it owns.
    void close() noexcept;

private:
    friend struct ip_tunnel_access;
    struct state;
    explicit ip_tunnel(std::shared_ptr<state> value) noexcept;
    std::shared_ptr<state> state_;
};
} // namespace pace::proxy
#endif
