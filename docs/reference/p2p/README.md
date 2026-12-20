# Peer-to-peer connections

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::p2p` connects two applications over UDP or TCP. Its authenticated checks establish reachability.
The returned stream and datagrams carry application bytes in cleartext. Use [WebRTC](../webrtc/README.md)
for a browser DataChannel, or add the protection your application needs before sending private data.

Build from source with `--p2p=y`. Include `<pace/p2p.hpp>` (`PACE_HAS_P2P`), link `pace_p2p` or import
`pace.p2p`. The module uses networking and crypto. It works without HTTP, TLS, DNS or a signaling server in PACE.

## Synopsis

| Application needs | Start with | Result |
|:--|:--|:--|
| One check against a known peer | `check_pair` | Local address as seen by the peer |
| A direct socket the application will drive | `gather`, `connect` | `selected_pair` and the same borrowed socket |
| Direct UDP with background consent | `gather`, `open_udp` | `udp_session` |
| A relay on this side | `allocate_turn`, `open_turn` | `udp_session` |
| Prefer direct with a relay available | `gather`, `allocate_turn`, `with_relay`, `open_ice` | One nominated `udp_session` |
| A reachable TCP listener on one side | `dial_tcp` and `accept_tcp` | A plain `tcp::stream` on each side |

## Types and functions

Use `make_credentials()` to generate fresh `credentials` (ufrag and password) per ICE generation. A
`description` carries those credentials and a vector of `candidate` entries, each with a foundation,
address, type, optional ufrag, priority and port. Exchange descriptions over a confidential, authenticated
channel. Authorize numeric destinations before passing them to any check, including addresses obtained from
mDNS. Run one endpoint with `ice_role::controlling` and the other with `ice_role::controlled`. Simultaneous
offers can change the final role.

1. Bind to a concrete local address. `gather` borrows the socket and returns its host candidate and any
   distinct server-reflexive mappings from the supplied STUN endpoints. It can reuse an explicitly supplied
   generation. A missing STUN reply leaves the host usable.
2. For incremental direct checks, construct `remote_candidates` with the other side's credentials. Pass it
   by reference to `connect` or `open_udp`. Call `add` on the same context as candidates arrive, then
   `finish()`. Unsupported or duplicate entries return false. Completion, timeout and cancellation seal the feed.
3. `connect` checks pairs and performs regular nomination. A `selected_pair` reports the local and remote
   candidate, role, check count and retransmissions. If you retain the socket, `reply_to_check` can produce
   a reply for a selected peer's authenticated STUN check. You own demultiplexing and consent renewal.
4. The managed alternatives take ownership of their sockets. Spawn `udp_session::run()` once. `send` checks
   consent at send time. `receive` returns one datagram, including an empty datagram, or `std::nullopt` after
   closure and drain. Inspect `pair()`, `writable()` and `stats()`. The `session_stats` counters include
   consent requests and replies and dropped datagrams.
5. For a restart, gather with new sockets and fresh credentials on **both** sides. Nominate the new session
   before calling `co_await session.restart(std::move(next))`. Use the same context and final role. Do not
   start a second pump. Reacquire `pair()` after the switch. `matches_generation` checks both sets of credentials.

A NAT may drop the first outgoing check before its peer opens a mapping. When the first authenticated
check from the peer arrives while that transaction is outstanding, PACE schedules a
[triggered check](https://www.rfc-editor.org/rfc/rfc8445.html#section-7.3.1.4) at the next pacing slot.
This uses a fresh transaction and increases `checks_sent`. A late response can still validate the path.
Nomination requires its own transaction. A retry of the same transaction counts toward `retransmissions`.

### Filtering remote endpoints

Pass an optional `endpoint_policy` after the timeout in `connect`, `open_udp` or `open_turn`, or after
`ice_options` in `open_ice`. Omit it to keep the usual ICE behavior. For example, to allow only the
canonical IP and port authorized by your signaling service for this generation, use

```cpp
pace::p2p::endpoint_policy allow = [authorized](const pace::udp::endpoint& peer) {
    return peer.address == authorized.address && peer.port == authorized.port;
};
auto session = co_await pace::p2p::open_udp(
    std::move(socket), local, remote, role, std::chrono::seconds(8), allow);
```

The synchronous callback runs on the owning context with a numeric address, concrete family and port.
It may run repeatedly. Keep it fast and stable for one generation. It covers signaled and trickled
candidates, authenticated peer-reflexive requests and the inner peer of a TURN indication. A rejected
peer gets no reply, check or nomination. A strict allowlist can exclude legitimate new NAT mappings.
If all usable pairs are denied once signaling completes, the attempt reports `std::errc::permission_denied`.
An allowed but unreachable peer can still time out. Supply a fresh policy when opening the replacement
session for a restart. The existing session continues consent checks on its pinned peer.

### Sharing a UDP reader with STUN

For an application that already reads the socket, create a `binding_transaction` for each discovery or
refresh. Use a numeric server of the socket's family. Keep the object alive until the send completes.
The transaction performs no I/O. Send its request from the socket whose mapping you want to measure.

```cpp
pace::p2p::binding_transaction binding(server);
co_await socket.send_to(pace::as_bytes(binding.request()), binding.server());
// In the existing reader, for each complete datagram:
if (binding.consume(sender, packet)) {
    update_mapping(*binding.mapped());
} else {
    dispatch_packet(sender, packet);
}
```

Here `packet` is a `std::string_view` of the received bytes. Skip truncated datagrams. Only one valid
success from the expected source and transaction is consumed. Other packets remain available to the
application. The limit is 2048 bytes. While `pending()`, the caller may resend the same request until
`expires()` (default 2 s, configurable from 1 ms to 60 s). Call `cancel()` to ignore late replies.
Use a new transaction ID by constructing a new object on the **same socket** for each refresh.
Public STUN mappings are observations and do not authenticate peers.

### TURN/UDP

Use a dedicated bound IPv4 socket and a `turn_server` with an authorized numeric endpoint and long-term
username and password. Keep these credentials private. `allocate_turn` returns a move-only `turn_allocation`.
For forced relay signal `local()`. For automatic selection signal the **single** description returned by
`with_relay(direct, allocation)` and pass that description and both paths to `open_ice`. Each end can choose
independently. The controlling end gives direct pairs a head start and nominates one valid pair. The controlled
end follows the nomination. `ice_options` defaults to a 500 ms relay delay within an 8 s overall check timeout.
The backup is allocated up front. Its failure at allocation time is visible to the caller, who can still
signal the direct description. After nomination an unused allocation is released. Switching a live path
requires a restart.

If a restart deliberately replaces a working server-reflexive path with a relay, call
`allocation.prefer_for_restart()` **before** copying or signaling `allocation.local()`. It changes that
relay's [type preference](https://www.rfc-editor.org/rfc/rfc8445.html#section-5.1.2.1) from 0 to 105,
above server-reflexive (100) and below peer-reflexive (110) and host (126). The controlling agent
still chooses the pair. Leave the default for a backup used with `with_relay`. Calling the method
again has no effect. A released or moved-from allocation throws `std::logic_error`.

Permissions are IP-scoped. ICE pins the selected port. `run()` refreshes the selected allocation and permission.
Use `release()` for an unused allocation and `shutdown()` on a managed session for best-effort deletion.
If `run()` fails or is cancelled, it also attempts to delete the allocation. A rejected `restart()`
consumes the replacement and releases its fresh relay on the same context. The previous path stays active.
Each deletion attempts one send with a 250 ms deadline. A lost packet leaves cleanup to server expiry.
`close()` closes immediately. This version uses Send and Data indications over UDP and an external TURN
server. TURN over TCP or TLS, IPv6 relay and TCP relay allocations are outside this implementation.

### Direct TCP

Exchange fresh credentials first. `accept_tcp` authenticates one connection on a borrowed listener.
`dial_tcp` targets its authorized reachable endpoint. Only the initial checks are framed. After nomination
choose application framing and encryption independently. A failed handshake keeps the listener available.
This path needs reachability in at least one direction, for example a forwarded port. It does not implement
simultaneous open or browser ICE-TCP.

## Errors, threads and lifetime

Invalid addresses, roles and generations throw `std::invalid_argument`. Watch for `std::length_error` on
candidate limits and `std::system_error` on deadlines, cancellation, lost consent or I/O failure. See
[errors](../errors.md). Use one owning `io_context` and one reader per socket. Keep a feed, borrowed socket
and buffers alive until their operations finish. Keep a managed session at a stable address until its pump
and all I/O have unwound. Never read STUN and payloads from the same socket in competing tasks.

## Limits and defaults

One UDP component, up to eight STUN servers, 64 candidates per description and 64 checked pairs per base.
Default timeouts are 2 s for gathering, 3 s for a single check and 8 s for nomination. Consent probes run
at randomized 4–6 s intervals. Sending stops after 30 s without a matching response or on an authenticated
refusal. The 32-datagram receive queue drops new arrivals when full. STUN frames are reserved.
