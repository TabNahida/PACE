# QUIC

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::quic` provides QUIC connections with independent, multiplexed streams, secured by TLS 1.3 with
peer verification by default.

| Header | Package config |
|:--|:--|
| `<pace/quic.hpp>` (content in `<pace/quic/connection.hpp>`: connections, listeners, streams and their options; `<pace/quic/listener_group.hpp>`: [listener groups](#listener-groups); `<pace/quic/policies.hpp>` and `<pace/quic/congestion.hpp>`: [policies](#policies); `<pace/quic/load_balancer.hpp>`; `<pace/quic/qlog.hpp>`: [qlog](#qlog)) | `quic = true` (also enabled by `http3 = true`) |
| `<pace/quic/custom_policies.hpp>` | `quic = true`; needed only for a policy set other than `default_policies` |

PACE implements QUIC v1 and v2 over its UDP sockets and accepts numeric IPv4 and IPv6 endpoints.
Enabling QUIC builds PACE TLS 1.3 automatically with the selected crypto provider. It defines `PACE_HAS_QUIC`.
The C++ named module is `pace.quic`. [DNS resolution](../dns/README.md)

## Transport

A listener, or a client connection, runs on one engine that owns its UDP sockets and timers and drives a protocol
core without I/O of its own (see [Architecture](../../explanation/architecture.md#tcp-and-http)).

The receiver extends consecutive ACK ranges in place. Reordered packets still merge adjacent ranges,
and duplicate packet numbers are counted once for ECN feedback. Each stream holds the buffer for its
first readable fragment directly and allocates a receive queue when another fragment needs to wait.

Use [`tls::config`](../tls/README.md#configuration) for credentials, trust, ALPN, ECH, tickets and early data.
QUIC servers ignore the TCP-only `tls::config::on_client_hello` callback without reporting an error.

Both peers must enable early data. Use `connection::connect_early(peer, name, request)` (the request is a
`std::span<const std::byte>`, copied before the call returns) to send a replay-safe first request and
`stream::received_early_data()` to check its delivery on the server. If early data is unavailable or rejected,
`connect_early` sends the request once with 1-RTT keys. `connect_early_batch(peer, name, requests, end)` takes a
`std::vector<std::vector<std::byte>>`, offers one request per bidirectional stream and returns the accepted prefix of
those streams, in order; send the remaining requests on ordinary streams after it returns. With `end =
early_fin::finish` each request ends with FIN; the default `early_fin::keep_open` leaves the streams open for writing.
`resumed()`, `ech_accepted()` and `early_data_accepted()` report the outcome of the handshake.

Share one `transport_options::tokens` cache across client connections to reuse address validation tokens; copies of
the options share it. `{.versions = {quic::version::v2, quic::version::v1}}` prefers v2 and allows v1. Add
`.initial_version = quic::version::v1` to send a v1 Initial and advertise a preference for upgrading to v2.
`.require_retry = true` requires address validation before the server allocates connection state.
A server sends each client one NEW_TOKEN token when its handshake completes. The token is bound to the client's IP
address and the QUIC version, is valid for 2 hours and validates one handshake. It is spent by the first Initial
that carries it and authenticates. A replayed token, or one presented
after the server has remembered 65,536 used tokens that have not yet expired, leaves the client unvalidated, so the
server still limits what it sends to three times what it received and may answer with a Retry. Retry tokens are
valid for 30 seconds. Both kinds are sealed with keys held in memory, so they do not outlive the listener.
After the handshake, `negotiated_version()` reports the version in use; it is empty before. `update_keys()` requires
handshake confirmation and acknowledgment of the current sending keys. Wait for transport events until
`can_update_keys()` returns true before starting an update. `rotate_connection_id()` uses a spare CID
supplied by the peer. Both operations throw `std::logic_error` if their prerequisites are missing.

`basic_listener<Policies>` owns the listening socket. Each path of a `basic_connection<Policies>` has its
own congestion controller. The `listener` and `connection` aliases use `default_policies` and link the
default instantiations from `pace_quic`. Include `<pace/quic/custom_policies.hpp>` to instantiate a custom policy set.
Code that does not depend on the policies can take a `connection_base&` or `listener_base&`.

```cpp
#include <pace/quic/custom_policies.hpp>

struct policies : pace::quic::default_policies
{
    using congestion_control = pace::quic::cc::select<pace::quic::cc::cubic, pace::quic::cc::bbr_v1>;
};

void authenticated(pace::quic::basic_connection<policies>& connection)
{
    connection.congestion().use<pace::quic::cc::bbr_v1>(); // Path 0 only.
}
```

`congestion(path_id)` returns the controller of one validated path, path 0 by default. Paths added later start from a
default-constructed controller, so name the algorithm in the policy (`using congestion_control = cc::bbr_v1;`) to
apply it to every path. Do not keep the reference across a change of path; see
[Lifetime and ownership](#lifetime-and-ownership).

The defaults are CUBIC, an identity packet transform, a PACE UDP socket, random 12-byte CIDs,
endpoint validation, minimum-RTT multipath scheduling, and no packet tracer. A custom congestion controller
satisfies `cc::controller`. Its callbacks receive a [`cc::sample`](#congestion-control) with byte counts,
transmission and feedback times, RTTs, delivery rate in bytes per second, ECN counters and the application-limited
flag. `congestion_window()` returns bytes and `pacing_rate()` returns bytes per second. The pacer starts with a 12,000-byte burst limit.
For backlogged primary-path 1-RTT data on a native PACE UDP socket, the limit can grow to one millisecond
at the controller's pacing rate, bounded by the bytes already delivered on the path and by 64 path-sized
datagrams. Idle credit and per-packet charges use the same one-nanosecond minimum interval for full-sized
packets. This limit is independent of whether the OS can submit multiple datagrams in one call. Protected data awaiting UDP, including an active write, counts
against the burst limit. A normal
data packet must fit the current congestion window with any bundled ACK. With PACE UDP sockets and
`io::injected::share`, PACE checks again before submitting the write, including after a wait for writability. If the window or MTU shrinks while a packet
is queued, the transport releases its in-flight credit and requeues its reliable frames. ACK-only packets and
the probes selected by PTO recovery can exceed the window. Recovery keeps a blocked probe selected until
admission and advances the PTO backoff only when a probe enters the send queue. NewReno is available as
`cc::new_reno`.

CUBIC and NewReno use the measured smoothed RTT, down to one microsecond, to calculate the pacing rate.
On a native socket, backlogged 1-RTT sends with the identity transform and tracing disabled can encrypt
directly into a bounded pool of worker-owned buffers. A socket can occupy two 64 KiB blocks out of four per worker. Each packet has its own nonce and authentication tag.
The worker also reuses send queue storage and scrubs settled STREAM buffers before caching them for another send.
The sender can compute AES header masks for several packets together and submit adjacent segments with Linux UDP GSO.
A due ACK can share a packet with eligible reliable frames. If pacing or the congestion window holds back the
data, the ACK can still travel on its own. On Linux, when the endpoint has one connection, an idle native writer
can submit its flight in the same reactor turn. Connections sharing an endpoint queue their flights so the socket
writer can send packets from several connections in one syscall. A partially accepted batch stays queued from the
first unsent packet.
The receiver can transfer ownership of a compact, in-order STREAM payload to an empty stream buffer.
Stream offsets and flow-control credit count only the application bytes.
When feedback postpones a recovery deadline, the connection can keep an already armed timer and check the
new deadline when it fires. An earlier deadline takes effect immediately.

An ACK that names a packet still awaiting UDP submission or definitively rejected locally is a connection
protocol error. A submitted write can be acknowledged while its local completion is pending.

Configure a packet transform per endpoint by passing its value after the client TLS configuration, or after the
server TLS configuration and CID issuer. For an injected socket pass the transform after the port adapter.
Each newly bound socket copies the configured value. Store shared state in the policy when several
ports should share a counter or other mutable data. The `encode` and `decode` hooks may resize
the UDP payload or return false to discard it.

Connections negotiate RFC 9221 DATAGRAM in each direction. Before connecting or listening,
`transport_options::max_datagram_frame_size` sets the receive limit including framing (default 65,527 bytes,
zero disables reception). After connecting, `max_datagram_size()` returns the send payload budget. By default it is
zero if the peer did not offer DATAGRAM. `send_datagram(bytes)` queues one message and `co_await receive_datagram()` returns one
owned message. The sender applies congestion control and pacing. Loss is final. Each queue holds up to 128 messages by default.
`send_datagram` throws `std::system_error` with `message_size` above
`max_datagram_size()`, `no_buffer_space` when the send queue is full, and `operation_not_supported` without a positive
advertised or assumed limit. `receive_datagram()` throws `operation_not_supported` when this endpoint disabled reception.

Since 1.5.0, `co_await connection.receive_datagram(buffer)` reuses a caller-owned buffer. The returned
`datagram_receipt::size` counts bytes copied. When `truncated` is true the suffix was discarded.
An empty message returns `{0, false}`. Keep the buffer alive until completion. The overloads share one reader.
The no-argument overload transfers ownership of the complete queued buffer.

Each direction has independent message and payload byte budgets. By default an arrival that exceeds either
limit is discarded. With `datagram_overflow::drop_oldest` the receiver removes as many old messages as needed.
A message larger than the byte budget is dropped without evicting anything. The sender always rejects overflow.

Call `connection.datagrams()` on the owning `io_context` to get a `datagram_statistics` snapshot. The `sent` and
`received` counters count DATAGRAM frames. The latter includes arrivals dropped by the receive queue.
`dropped_incoming` counts local receive drops. `rejected_outgoing` counts full send queues and local failures
after enqueue, such as a path MTU reduction. Calls that exceed the negotiated frame limit never reach the queue.
`lost` estimates network loss from packets declared lost. A late ACK does not reduce the count.

For a peer known to accept QUIC DATAGRAMs despite omitting `max_datagram_frame_size`, set
`options.assume_peer_max_datagram_frame_size = 1200;` before creating the listener or connection (since 1.1.1).
This compatibility option defaults to zero (off). It takes effect only after receiving the peer's transport
parameters and only when that field is absent. An explicit value, even zero, always wins. A 1200-byte frame
allows at most 1199 payload bytes. The current path MTU may reduce that further, so check `max_datagram_size()`
before sending. This option leaves the receive limit and HTTP Datagram negotiation unchanged. Use it only with
known peers since an endpoint that cannot accept these frames may close the connection.

`connection::statistics()` returns RTTs, congestion window and bytes in flight, pacing rate in bytes
per second, sent and authenticated received protected packet and byte counts, and packets declared lost.

### Sharing an application-owned UDP socket

Set the endpoint's `packet_io` policy to `pace::quic::io::injected` and pass
`pace::quic::io::injected::share(socket)` as its port adapter. The application owns the bound socket and runs the
receive loop on its context. Classify each complete datagram and pass QUIC traffic to `inject()`. Application
calls to `send_to()`, `send()` and `send_batch()` on that socket share one send permit with QUIC. Both sources
wait for an in-progress write, including a write waiting for the socket to become writable.

Keep the socket at the same address until the endpoint and its pending operations have finished. When supplying
a custom `injected::send` callback, coordinate its access with any other producer that writes to the same
underlying transport. An injected port is one socket: `add_path`, `rebind` or `migrate` to another local address
reports `operation_not_supported`, as do `switch_route` and `switch_ports` even for a new remote port alone, and `set_preferred_address` and `add_port` throw `std::logic_error`.
[`io::injected`](#packet-transform-packet-io-and-connection-ids) ·
[Sharing a port in the QUIC tutorial](../../tutorial/13-quic-and-http3.md#share-a-udp-port)

### Connection migration and NAT rebinding

A client can change its UDP binding while streams on the connection stay open. Supply a
numeric local address and use port zero to let the OS choose an available port.

```cpp
co_await connection.rebind({"127.0.0.1", 0});
auto bound = connection.local_endpoint();
```

Use `co_await connection.migrate(bound, alternate_peer)` to probe another numeric address or port
that routes to the same QUIC server. Both calls wait for handshake confirmation and, when the peer
uses connection IDs, an unused peer CID. The client continues using the old path while validating the new one.
Validation gives up after three probe timeouts (RFC 9000 section 8.2.4) and reports `std::errc::timed_out`; the old
path remains available. The waits before the probe have no limit of their own: bound them with
[`with_deadline`](#timeouts). After success, `local_endpoint()` and `remote_endpoint()` report the selected endpoints.

`hop_ports(ports, interval)` visits each remote port in order on the current server address, waiting `interval`
before each validated migration. It needs a nonempty list without port 0 and a positive interval
(`std::invalid_argument`). A failed probe reports its error and leaves the previous route usable.

A server can call `listener.set_preferred_address(local)` to bind a second, explicitly addressed UDP port and
advertise it as its preferred address (RFC 9000 section 9.6) on future handshakes. It returns the bound address and
rejects a wildcard or scoped address with `std::invalid_argument`. A second call, or a call on a listener with an
injected port, throws `std::logic_error`. A client
reads the authenticated addresses with `preferred_addresses()`, in local-family preference order, and moves with
`migrate(connection.local_endpoint(), address)`. Other connections stay on the original port. The preferred port
takes packets only for connection IDs the server issued: a new client's first Initial sent there is dropped.

To listen on several ports, a range that clients hop across for example, call `listener.add_port(local)` once per
port. Each binds another UDP socket that feeds the same listener: new clients start their handshakes on any of the
ports and are accepted like the others, Retry, Version Negotiation and stateless resets answer from the port the
datagram arrived on, and a connection answers from the port its client's packets arrive on. A client that moves to
another of the ports with `hop_ports()` or `migrate()` is validated as an ordinary migration, after which the
server answers from the new port. `add_port` returns the bound address (with the port the system chose for port 0),
may bind a wildcard address, and can be called any number of times; the sockets close with the listener. It throws
`std::logic_error` on a listener with an injected port and on one of a listener group, whose port belongs to every
worker (give each port its own group instead), and `std::system_error` when the bind fails. Each port costs a
socket descriptor and a receive loop with a 64 KiB buffer, about 576 KiB on Linux with batched receives: for a range
of hundreds or thousands of ports, forward the range to one port with the firewall (DNAT) instead.

Servers automatically validate changes to a client's observed UDP address, including NAT port
changes. A server can set `active_migration = false` in its transport options before listening. Clients then
report `operation_not_supported` for `rebind`, `hop_ports`, `switch_route`, `switch_ports` and for `migrate` to an
address that is not a preferred address, while a NAT port change using the existing CID can still be validated. A
path policy whose `accept` returns false makes `migrate` and `add_path` report `permission_denied`. An IP address change resets RTT and congestion
estimates. A port-only change preserves them.

The server charges the candidate path's amplification budget after building and protecting each packet.
If packet preparation fails, the available credit can still be used to send a connection close.

With qlog enabled, `quic:tuple_assigned` identifies the local and remote endpoints.
`quic:migration_state_updated` records probing, validation, completion or abandonment on that tuple.
Match the eight-byte `data` values of PATH_CHALLENGE and PATH_RESPONSE frames to follow a probe.

#### Switching routes without validation

`switch_route(local, remote, linger)` (added in 1.1) moves a client to another route at once, without path validation.
Every packet from then on leaves from `local` (port 0 opens a new socket on an ephemeral port) to `remote`, and a PING
follows at once. `local` may change freely, its address included, but `remote` must be the current server address with
the same or another port: the family, the address and, for a scoped IPv6 address, the scope must match
`remote_endpoint()`. It uses a fresh connection ID when the server has issued a spare one (RFC 9000 section 9.5), and
the current one otherwise. The route left behind, its socket and server port, lingers for `linger`: its socket sends
no application data any more, but takes the packets that server address still sends it (answers to packets sent before
the switch), and answers a PATH_CHALLENGE from it there with the connection ID that route used, so that no connection ID
appears on both routes. Packets from any other address are refused there. When the linger ends the route closes: its
connection ID is retired and its socket, unless still in use, closes. A `linger` of zero closes it at once, and a
connection that closes ends its lingering routes with it. When `local` is the current socket, only the server port
changes, and the previous one is still heard on that socket during the linger, as behind a DNAT whose answers in flight
still come from the previous port. Like `migrate`, the call waits for handshake confirmation, bounded only by the
enclosing boundary, and keeps RTT and congestion state unless the local IP address changes (which resets them, RFC 9000
section 9.4). Streams, DATAGRAMs, the keep-alive and the idle timer carry on.

`switch_ports(ports, interval, linger)` (added in 1.1) is port hopping without validation: after each `interval` it
calls `switch_route` from a new socket on the current local address to the next port of the current server address.
Its schedule is checked as for `hop_ports`, and a negative `linger` throws `std::invalid_argument` as well.

Each lingering route keeps the server's connection ID it used until it closes, and a PACE client lets the server
issue four (active_connection_id_limit): the one in use, a spare for the next switch, and two for lingering routes.
When a switch leaves no spare, the routes that hold the oldest lingering connection ID close early, so that it
retires and the server issues another in time for the next switch; a switch that still finds none keeps the current
connection ID, which links the two routes. Keep `linger` at most about twice the hop `interval` for every route to
linger its full time.

A new local socket alone, on the same or another local address, is ordinary RFC 9000 migration: probing first is
optional (section 9.1), and the server validates the client's new address itself, as a PACE server does. RFC 9000 has no
server migration, so another server address is refused, the IPv4-mapped IPv6 form of an IPv4 server address included,
which belongs to another family; `migrate` validates a new server address first, such as a preferred address (section
9.6). A preferred address on the current server address is just another port here, and a PACE server validates the
client on it before answering from it. A new server port is outside RFC 9000 too, which is why this is an explicit
choice: it works only with a server that takes the client's packets on that port and follows the client's address
change, such as a server whose port range the firewall forwards (DNAT) to one socket, or a PACE listener with
`add_port`. This is how Hysteria 2 port hopping reaches quic-go servers that run with `DisablePathManager`, which never
answer PATH_CHALLENGE, so `migrate` and `hop_ports` give up there after three probe timeouts. A route the server does
not follow leaves the connection to its idle timeout once the previous route has closed; prefer `migrate` when the
server is unknown.

```cpp
using namespace std::chrono_literals;

// A Hysteria 2 style hop: a new socket and the next port of the server's range every 30 seconds.
co_await connection.switch_ports({20000, 20001, 20002}, 30s, 2s);
```

`switch_route` throws `std::invalid_argument` for port 0, mixed address families, a server address other than the
current one or a negative `linger`; `std::logic_error` on a server, before `connect()`, and while a `migrate` or another
`switch_route` is in progress; and `std::system_error` with `operation_not_supported` on an injected port, after path 0
was abandoned, or when the server disabled active migration (even towards a preferred address, which `migrate` validates
first), and with `permission_denied` when the path policy refuses `remote`. Calling it with the current route does
nothing. `switch_ports` throws `std::logic_error` while a `hop_ports` or another `switch_ports` runs, and
`operation_not_supported` on a server as well. Binding `local` to the port of a socket that a validated migration left a
moment ago can fail with the system's address-in-use error until that socket has sent its last answer.

### Multipath negotiation and validation

Set `initial_max_path_id = 2` in both endpoints’ transport options before connecting or listening to
allow paths 0, 1 and 2. The default is `std::nullopt`. One-sided offers use ordinary single-path
QUIC. Zero negotiates the extension with only path 0. Either endpoint can subsequently call
`connection.increase_max_path_id(n)` to raise its advertised limit. PACE accepts local limits
from 0 to 8. Each connection negotiates fresh limits, including when resuming a session.

```cpp
if (connection.multipath_negotiated())
{
    auto id = co_await connection.add_path({"127.0.0.1", 0}, connection.remote_endpoint());
    auto paths = connection.validated_paths(); // Includes path 0 and the new ID.
}
```

Only clients initiate paths; without negotiated multipath, `add_path` reports `operation_not_supported`. The call
waits for handshake confirmation, a free path ID, a CID for the same path ID from each endpoint, acknowledgment of the
client CID, and a matching response to a padded challenge. Validation gives up after three probe timeouts with
`std::errc::timed_out`; the waits before it are bounded only by the enclosing boundary ([Timeouts](#timeouts)).
Servers independently validate the return route and enforce its amplification limit.
Paths may share a UDP four-tuple. Each has its own CIDs, 1-RTT packet numbers and nonce domain.
A failed probe consumes its path ID. Exhausting the allowed IDs reports `no_space_on_device`.

Pass an OS interface index as the third argument of `add_path(local, peer, index)` to bind
a new UDP socket to that interface. An unavailable interface reports a socket error.
A path policy can implement `initially_backup(id, local, peer)` for newly validated additional paths
and `abandon_after_pto(id, consecutive)` to retire a silent route when an alternative is available.
The default announces new paths as available and waits for three consecutive probe timeouts.
Path statistics expose both the locally advertised and peer-advertised backup status.

### Data scheduling and failover

The default `sched::min_rtt` sends STREAM, DATAGRAM and queued 1-RTT control frames on the writable
available path with the lowest smoothed RTT. Each validated path tracks its own packet numbers, RTT,
congestion window, pacing and loss timer. A matching challenge response supplies its first RTT sample.
After validation, PACE returns PATH_ACK on the incoming path. Cross-path ACKs acknowledge delivery
without contributing a same-path RTT sample. Each local UDP binding has its own send queue and writer, so
a write suspended on one binding leaves other bindings able to send. Rebinding leaves pending writes tied
to the socket selected when they were queued. The client invalidates queued Initial packets when its first
successful Handshake write discards the Initial keys.

Each endpoint chooses its own scheduler. To use primary/backup for both directions, instantiate the client and listener with the same policy.

```cpp
struct standby : pace::quic::default_policies
{
    using scheduler = pace::quic::sched::primary_backup;
};
using client_type = pace::quic::basic_connection<standby>;
using listener_type = pace::quic::basic_listener<standby>;
```

`primary_backup` uses the lowest available path ID, initially 0, and waits through pacing or window
limits on that path. Either policy gives available paths priority over paths the peer marks as backup.
Call `connection.set_path_backup(id, true)` to request backup treatment **at the peer** and pass
`false` to advertise availability again. A custom scheduler takes a nonempty
`std::span<const sched::path_candidate>` and returns a candidate ID.

With a validated alternative, three consecutive probe timeouts without acknowledgment, a local socket
failure, a socket that stays unwritable for three probe timeouts, or a peer PATH_ABANDON can move traffic off the
failed path. While a path's socket is unwritable its probe timer waits, since nothing it queued has left; on a
connection's only path it waits until the socket drains or the idle timeout closes the connection. Outstanding reliable frames can
be retransmitted on the survivor. If the last validated path fails while a backup is being validated,
queued stream data waits for the matching challenge response. During that wait, `validated_paths()` is empty
and the original validation deadline still applies.
A DATAGRAM already sent is never retransmitted. Path IDs in
`validated_paths()` reflect the change. Packet and byte counters cover the connection, while RTT and
congestion statistics and `path_mtu` refer to the selected sending path. Each validated path runs its
own MTU discovery and ECN validation. The sender splits STREAM frames to fit the selected path,
including after failover. For a DATAGRAM, the scheduler chooses among paths that can carry the whole
frame. If every eligible path shrinks below the queued frame size, the sender drops the datagram.

On an established connection, `connection.statistics(path_id)` returns a
`std::optional<pace::quic::path_statistics>` snapshot on the owning IO context. Use IDs from
`validated_paths()`, including ID 0 on a single-path connection. Unknown, validating and abandoned IDs
return `std::nullopt`. A snapshot contains the smoothed, minimum and latest RTT in microseconds,
congestion window and bytes in flight, pacing rate in bytes per second, path MTU in UDP payload bytes,
ECN state, and the backup status advertised by this endpoint (`local_backup`) and by its peer (`peer_backup`).
A zero `min_rtt` indicates that the path has no RTT sample yet. The `ecn` field takes
one of the `pace::quic::ecn_state` values `idle`, `testing`, `unknown`, `capable` or `failed`.

Each snapshot reports cumulative `packets_sent`, `packets_received`, `bytes_sent`, `bytes_received`
and `packets_lost` for that path ID. The sender counts protected packets before the outbound transform.
The receiver counts authenticated packets that pass header checks, including duplicate arrivals.
Byte totals include the QUIC header and authentication tag. Handshake traffic belongs to path 0.
ACK-only packets, probes and retransmissions count on the path carrying them. A loss reported through
cross-path feedback belongs to the original sending path. Connection totals include retired paths.

After multipath negotiation, `quic:recovery_metrics_updated` identifies each sample by `data.path_id`
and tuple. It records RTT in milliseconds, congestion window and bytes in flight, pacing rate in bits per
second, PTO count and the five cumulative traffic counters. When only traffic changes, the transport
coalesces counter updates and flushes outstanding changes before closing the trace.
Each `quic:congestion_state_updated` transition belongs to the same path as its
controller. Custom controllers can supply state names through `state_name`.

With qlog enabled, `pace:path_selected` records the scheduled 1-RTT packet number, path ID, scheduler,
smoothed RTT in microseconds and tuple. `pace:path_switched` records the old and new IDs and the trigger.
`pace:path_state_updated` records negotiation on path 0 and validation
start, success and abandonment on additional paths. Correlate `header.path_id` with the event's
`tuple` and the path ID in `path_ack` frames. The trace declares the PACE multipath schema
alongside the IETF QUIC event schema. [PACE multipath CDDL](multipath.cddl) · [RFC 10069](https://www.rfc-editor.org/rfc/rfc10069.html)

### Path MTU discovery

After handshake confirmation, the transport probes each validated path with an encrypted PING
padded to an exact UDP payload size. Only an ACK covering that packet number in the probed path’s number space confirms the size.
`connection.statistics().path_mtu` reports the current UDP payload limit in bytes, excluding IP and
UDP headers. `connection.max_datagram_size()` uses the largest eligible path MTU and accounts for QUIC framing and the peer's
DATAGRAM limit. Set `transport_options::max_datagram_frame_size` on the receiver before connecting
or listening to change that receive frame limit.

Each new path starts at 1200 bytes. After handshake confirmation, a backlogged connection can start probing
once it has delivered its initial window. Resumed connections that sent early data keep their startup delay.
Each probe requires pacing and congestion credit, and only its acknowledgment raises the limit. The first larger probe
targets a 1252-byte UDP payload to allow for CONNECT-UDP overhead. On Linux, a native UDP socket uses the egress interface MTU and the peer's UDP payload
limit as upper bounds. After confirming an Ethernet-sized packet, each larger probe carries at most twice
the last confirmed payload. If the interface MTU is unavailable, the search assumes a 1500-byte link
(1472 bytes of UDP payload on IPv4 and 1452 on IPv6). Three missed probes above 1200 bytes narrow the search. At 1200 bytes, missing ACKs delay the next probe
while path recovery handles reachability. A local size error at 1200 bytes rules out that path. A result below the
ceiling is revisited after ten minutes. Repeated loss of large data packets returns the sender to
1200 bytes and restarts discovery. Reliable stream data is split to fit, and queued unreliable
DATAGRAM frames that exceed the new limit are dropped. Probe loss alone leaves the congestion
window intact. With a custom packet transform or a socket without DF support, the limit stays at 1200.

In qlog, `quic:mtu_updated` carries the tuple, the new estimate, the previous estimate when available,
and `done` when the search settles. Multipath traces include `data.path_id` even when paths share a tuple. Sent and lost probe packets carry `is_mtu_probe_packet`.
[RFC 8899](https://www.rfc-editor.org/rfc/rfc8899.html) and
[QUIC path MTU discovery](https://www.rfc-editor.org/rfc/rfc9000.html#section-14.3).

### Explicit Congestion Notification (ECN)

PACE tests each active IPv4 or IPv6 path by marking ordinary ack-eliciting 1-RTT packets
with ECT(0). The trial marks up to ten packets and runs for at most three probe timeouts (PTOs).
The trial budget includes the peer's maximum ACK delay, including before handshake confirmation.
ACK-only traffic, path-validation packets, MTU probes and PTO probes stay unmarked. On receive, each
successfully processed packet contributes its IP codepoint once to that packet number space's ACK_ECN
counters, including when several QUIC packets share one UDP datagram.

An advancing ACK with consistent counters validates the path. An increase in validated CE feedback
signals congestion to the controller of the path identified by the ACK. A PATH_ACK can return on a different path. Custom controllers can implement `on_ecn_ce(const cc::sample&)`
to handle CE separately. Controllers without it receive a congestion notification
through `on_loss` with zero lost bytes. An invalid report or a path that drops the marked traffic
disables outgoing marking. Streams continue, and the receiver still reports marks from the peer.
Active migration and NAT rebinding start a fresh trial when the new path becomes active.

With qlog enabled, `quic:ecn_state_updated` identifies the tuple and records the new state, previous
state when available, and trigger. In multipath traces it also records `data.path_id`. A successful trial reaches `capable`. A trial that exhausts its
marking budget enters `unknown` while waiting for feedback. A `failed` event explains why marking
stopped. Received and sent ACK frame records expose the `ect0`, `ect1` and `ce` counters.
[RFC 9000 §13.4](https://www.rfc-editor.org/rfc/rfc9000.html#section-13.4).

### Routable connection IDs

Use one shared issuer per server ID and configuration across workers. The server generates a fresh
nonce for each CID. Configure the load balancer with the same rotation slot, server ID width, nonce
width and optional 16-byte AES key. Pass the complete destination CID to `config.decode(cid)` and
look up the returned server ID in your routing table. An unknown slot or malformed length yields
`std::nullopt`. Clients can choose their initial destination CID, so the router also needs a fallback
for unknown servers. [QUIC-LB draft 22](https://datatracker.ietf.org/doc/html/draft-ietf-quic-load-balancers-22)

```cpp
#include <pace/quic/custom_policies.hpp>
#include <pace/quic/load_balancer.hpp>

struct routed : pace::quic::default_policies
{
    using connection_id = pace::quic::cid::quic_lb;
};

pace::quic::basic_listener<routed> listen_routed(
    pace::io_context& io, const pace::tls::config& tls, pace::udp::endpoint local,
    pace::quic::cid::quic_lb issuer)
{
    return {io, local, tls, issuer};
}
```

Construct the issuer with a routing configuration and a server ID, for example
`pace::quic::cid::quic_lb issuer(pace::quic::cid::lb_config({.server_id_size = 3, .nonce_size = 8, .key = key}),
{std::byte{0}, std::byte{0}, std::byte{7}});`.
Install the next slot on the load balancer first, then call `issuer.rotate(next, server_id)`.
All copies of the issuer use the new slot for future CIDs. Continue decoding the old slot while
connections using it remain active. Live rotation preserves the total CID length and uses a fresh encryption key. If the nonce space
is exhausted, the issuer switches to random CIDs with reserved slot 7 for fallback routing. Use a fresh
key and slot when starting a new issuer after a restart, or supply unique nonces from persistent
storage to `lb_config::encode(server_id, nonce)`. A plaintext configuration requires unlinkable nonces.

```cpp
namespace pace::quic::cid
{
struct lb_options
{
    unsigned rotation = 0;           // Config rotation codepoint, 0 to 6.
    std::size_t server_id_size = 0;  // Bytes of server ID in each CID.
    std::size_t nonce_size = 0;      // Bytes of nonce in each CID.
    std::vector<std::byte> key;      // Empty for plaintext CIDs, or a 16-byte AES key.
    bool encode_length = true;       // Whether the first octet encodes the CID length.
};

class lb_config
{
public:
    explicit lb_config(const lb_options& options);
    unsigned rotation() const noexcept;
    std::size_t cid_size() const noexcept;
    std::vector<std::byte> encode(std::span<const std::byte> server_id, std::span<const std::byte> nonce) const;
    std::optional<std::vector<std::byte>> decode(std::span<const std::byte> cid) const;
};

class quic_lb
{
public:
    quic_lb(lb_config config, std::vector<std::byte> server_id);
    std::vector<std::byte> operator()() const;
    void rotate(lb_config next, std::vector<std::byte> server_id);
};
}
```

`lb_config` is one immutable routing configuration; its constructor throws `std::invalid_argument` for sizes or a
key the draft does not allow, such as a rotation above 6, an empty server ID, a nonce shorter than 4 bytes or a key
that is not 16 bytes. `cid_size()` is the length of each wire CID. `decode(cid)` accepts a complete wire CID,
including any server-use suffix. `quic_lb` is a `connection_id` policy: copies share one nonce sequence and rotation
state across listeners and workers. `rotate` keeps the wire CID length of a live listener and throws
`std::invalid_argument` when the next configuration would change it.

### Acknowledgement frequency

PACE implements [draft-ietf-quic-ack-frequency-14](https://www.ietf.org/archive/id/draft-ietf-quic-ack-frequency-14.html)
with its provisional code points. Each endpoint advertises `min_ack_delay` (`transport_options::min_ack_delay`,
1 ms by default) and follows the ACK_FREQUENCY and IMMEDIATE_ACK frames its peer sends: it acknowledges once it
holds more unacknowledged ack-eliciting packets than the requested threshold or after the requested delay, at once
for an IMMEDIATE_ACK, for reordering beyond the requested reordering threshold, and, above a threshold of 1, for
the first CE-marked packet of a run. Until a request arrives it keeps RFC 9000's rule: every second ack-eliciting
packet, and any packet out of order.

The 1-RTT sender tracks packet numbers and times for up to 256 recent declared losses per path.
Only a late ACK confirming a spurious loss on the active path opens a temporary reordering window.
The packet threshold can grow to 256. The time threshold accounts for RTT variation and peer ACK delay,
with the adaptive component capped at 250 ms and the ordinary delay as a floor. The defaults return after
two seconds without further significant reordering. Migration resets the window. Handshake and 0-RTT
packets do not participate.

With `request_ack_frequency`, a sender asks for fewer acknowledgements on a single-path connection: at most one
per tenth ack-eliciting packet and four per congestion window, at least four per round trip but no later than the
peer's own `max_ack_delay`, and an immediate one after a reordering of three packets, the initial packet threshold
for loss detection. It updates the request at most once per round trip, and its probe timeouts carry IMMEDIATE_ACK. The
option is off by default: fewer ACKs cost the receiver and the reverse path less, but the sender's congestion
controller and loss detection see coarser feedback.

When the window is small (up to 32 full packets) and a 1-RTT packet declared lost within the
last two seconds is still unacknowledged, the requested ACK delay drops from a quarter to an
eighth of the smoothed RTT, within the peer's delay limits. Packet aggregation stays unchanged.
This can cost extra ACKs on the reverse path. The normal delay policy resumes when the window
grows, the loss ages out or late feedback confirms reordering.

### Listener groups

A `basic_listener` serves its port from one `io_context`. A `basic_listener_group` serves one UDP port from every
worker of a [`runtime`](../runtime/README.md): `group[i]` is the listener of worker i, used only on
`workers.context(i)`, where it accepts the connections that worker owns.

```cpp
#include <pace/quic.hpp>
#include <pace/runtime.hpp>

pace::task<void> serve(pace::quic::listener& listener)
{
    for (;;)
    {
        auto connection = co_await listener.accept();
        // ... serve the connection on this worker ...
    }
}

void run(const pace::tls::config& tls)
{
    pace::runtime workers(4);
    pace::quic::listener_group group(workers, {"0.0.0.0", 4433}, tls);
    for (std::size_t i = 0; i < group.size(); ++i)
    {
        workers.context(i).spawn(serve(group[i]));
    }
    workers.run();
}
```

The kernel hashes UDP datagrams by their addresses, and a client's addresses change when its NAT rebinds, when it
migrates and on each multipath path, so a group routes by connection ID instead. Each worker issues connection IDs
that end with its index: the connection ID policy's ID with one octet appended, so IDs of a policy may have at most
19 octets. Every datagram whose destination connection ID ends with a worker's index reaches that worker. A client's
first Initial and 0-RTT packets carry a connection ID the client chose. Where the kernel spreads a port's datagrams across its sockets by address (Linux,
FreeBSD), they stay with the worker whose socket receives them, as every later packet from that address does, even
when the client's choice happens to end with another worker's index. Where one socket receives every datagram, they
go to the worker that octet names or a hash of the connection ID picks, so every retransmission reaches the same
worker.

Once the server's connection IDs are in use, a datagram reaches its worker like this:

```mermaid
flowchart TD
    dgram["datagram whose destination connection ID<br/>ends with worker k's octet"] --> ebpf{"Linux, with the<br/>eBPF program loaded?"}
    ebpf -->|yes| own["the kernel delivers it<br/>to worker k's socket"]
    ebpf -->|no| arrive["it arrives at some worker's socket:<br/>by address hash, or the one socket"]
    arrive --> same{"is that worker k?"}
    same -->|yes| handle["worker k handles it"]
    same -->|no| forward["handed to worker k through a queue<br/>and a wake-up of its context"]
    own --> handle
    forward --> handle
```

- **Linux.** Every worker binds its own socket to the port with `SO_REUSEPORT`, and sends from it, so replies keep
  the address the client used. An eBPF program attached to the sockets (`SO_ATTACH_REUSEPORT_EBPF`) selects the
  owning worker's socket from a `BPF_MAP_TYPE_REUSEPORT_SOCKARRAY`; other datagrams keep the kernel's hash. PACE
  assembles the program and loads it with the `bpf()` system call, without libbpf. Loading needs CAP_BPF (Linux 5.8
  and later) or CAP_SYS_ADMIN; unprivileged BPF does not cover these program and map types. When it fails,
  `routing()` reports `worker_routing::forwarding` and `routing_diagnostic()` the failed call and its error.
- **Forwarding.** Without the eBPF program the worker that receives a datagram of another worker's connection hands
  it over in the process, through a queue and a wake-up of that worker's context. `forwarded_datagrams()` counts
  them. FreeBSD binds with `SO_REUSEPORT_LB`. On macOS one socket of the port receives every datagram, so the other
  workers receive through it.
- **One socket.** Where `SO_REUSEPORT` does not exist (Windows), and with `listener_group_options::single_socket`,
  only the first worker binds a socket. It receives every datagram and sends the packets of every worker, applying
  its packet transform to all of them. It tells each worker what became of its packets, so a datagram too large for
  the path counts against that worker's path MTU search; a worker stops handing packets over while 1,024 are
  unsettled. If the first worker's listener closes before the others, its own connections and `accept()` end as
  usual (`is_open()` turns false), but the socket stays open, and new connections go to the other workers, until
  the last of them closes: the workers can drain in any order.

The workers share the keys of Retry and NEW_TOKEN tokens, so a token one worker issued validates at any other, and
the key of stateless reset tokens. A datagram for a worker whose listener has closed is answered by the worker that
receives it, with a stateless reset its client accepts. A stateless reset from a client, which carries no
connection ID of the server, is checked by every worker, at most 1,024 times a second for the group. Off-path
junk of the same shape draws from that budget too, so under such traffic a client's reset may go unchecked and its
connection end by idle timeout instead. `dropped_datagrams()` counts the datagrams lost between workers.

A worker's last connection-ID octet is visible on the wire: an observer can tell which worker serves a connection,
and links its connection IDs across a migration by those few bits. With a `cid::quic_lb` issuer the octet follows
the QUIC-LB connection ID as a server-use octet, counted in an encoded length, so an external load balancer still
decodes the server ID; `rotate` it as usual. Copies of the issuer share its state across the workers.

A group's listener cannot `set_preferred_address` or `add_port` (`std::logic_error`): the port belongs to every
worker.

Before the workers share the port, the group binds it once without `SO_REUSEPORT`, so a port another socket already
holds fails with `address_in_use` instead of being shared. A process of the same user can still bind the port
with `SO_REUSEPORT` afterwards: it then receives part of the datagrams and may replace the eBPF program. Run
servers that must not share their ports under users of their own, as for TCP listeners with `reuse_port`.

### qlog

Set `transport_options::qlog` on a client or listener to trace its connections, whatever its policy set. Each
connection writes a separate RFC 7464 JSON text sequence, with the original destination CID as the group ID shared
by both endpoints. Create the output directory before starting the endpoint.

```cpp
pace::quic::listener listen_traced(
    pace::io_context& io, pace::udp::endpoint bind, const pace::tls::config& server)
{
    return pace::quic::listen(io, bind, server, {.qlog = pace::quic::trace::qlog::directory("traces")});
}
```

Clients pass the same transport option to `connection` or `quic::connect`. A default-constructed `trace::qlog`
writes to the directory named by `QLOGDIR`; an unset or empty value writes nothing. An empty
`transport_options::qlog`, the default, disables qlog. Pass the transport options when constructing the endpoint.

For a callback sink, pass `trace::qlog(factory)`. The factory receives a suggested filename once
per connection and returns a callable accepting one complete record as a `std::string_view`.
For in-memory output, use `trace::qlog::streams(factory)` and retain a fresh
`std::shared_ptr<std::ostringstream>` for each filename. Callbacks run synchronously on the
owning IO context. A factory can decline a connection by returning an empty writer. A writer that
throws is disabled for the rest of that trace. [`trace::qlog`](#packet-tracing)

Events cover connection start/close, address tuples, packet send/receive/drop/loss, frame headers,
transport parameters, RTT and congestion metrics, controller state changes, and TLS key generations.
Packet records carry lengths and frame metadata. Payload bytes, traffic secrets and token contents
are omitted. On a multipath connection, path events carry the path ID as described
[above](#data-scheduling-and-failover).

The qlog output follows [qlog main schema 15](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-main-schema-15.html)
and [QUIC events 14](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-quic-events-14.html).
An endpoint that advertises `min_ack_delay` or sets `request_ack_frequency` also declares
`urn:pace:qlog:ack-frequency-1`: the `ack_frequency` and `immediate_ack` frames and the `min_ack_delay` transport
parameter, described by the [PACE ACK Frequency CDDL](ack-frequency.cddl).
For qvis releases using its 0.3 importer, run the following command from the repository root and
open `view.sqlog` in qvis.

```sh
python3 scripts/qlog_to_qvis.py connection.sqlog > view.sqlog
```

## Synopsis

```cpp
#include <pace/quic.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <iostream>
#include <string>

pace::task<std::string> read_to_fin(pace::quic::stream& stream)
{
    std::array<char, 4096> buffer{};
    std::string bytes;
    while (auto count = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        bytes.append(buffer.data(), count);
    }
    co_return bytes;
}

pace::task<void> echo_once(pace::quic::listener& listener)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    co_await pace::write(stream, "echo: " + co_await read_to_fin(stream));
    stream.finish_write();
    co_await stream.drain();
}

pace::task<void> ask(pace::quic::listener& listener, const pace::tls::config& client_config)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto server = group.spawn(echo_once(listener));
            auto connection = co_await pace::quic::connect(client_config, listener.local_endpoint(), "localhost");
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes("hello"));
            stream.finish_write(); // FIN on our direction; the reply still arrives.
            std::cout << co_await read_to_fin(stream) << '\n';
            co_await std::move(server); // Keep the connection open until the server has its acknowledgement.
        }
    );
}

int main()
{
    pace::tls::config server_config;
    server_config.identity = pace::crypto::credentials::from_pem_files("localhost.pem", "localhost-key.pem");
    server_config.alpn = {"example"};

    pace::tls::config client_config;
    client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("ca.pem");
    client_config.alpn = {"example"};

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
            co_await ask(listener, client_config);
        }
    );
}
```

## Types

The synopses below omit attributes: accessors, statistics, `listen`, `max_datagram_size`, `validated_paths`,
`congestion` and the `cid` and `trace::qlog` results are `[[nodiscard]]`.

### `stream_type`

`stream_type::bidirectional` and `stream_type::unidirectional` select the direction of a stream opened with
`connection::open_stream()`.

### `version`

```cpp
enum class version : std::uint32_t
{
    v1 = 0x00000001, // RFC 9000
    v2 = 0x6b3343cf  // RFC 9369
};
```

The QUIC versions PACE implements. Other values travel only in version negotiation. `transport_options::versions`
and `initial_version` take these values, and `connection_base::negotiated_version()` returns
`std::optional<version>`, empty before the handshake.

### `early_fin`

`early_fin::keep_open` leaves each stream of `connect_early_batch` open for writing after its request;
`early_fin::finish` sends FIN with the last bytes of each request.

### Configuration

Use `tls::config` for clients and servers. A server can load a PEM certificate chain and unencrypted private key
with `crypto::credentials::from_pem_files(chain, key)`. The private key must match the leaf certificate.
Clients use system trust by default and can extend it with
`crypto::trust_store::system_default()->with_roots_from_pem_file(path)`.

For mutual TLS, set the client's `identity` or `select_client_identity`. On the server, set
`client_auth = pace::tls::client_authentication::require` and a client verification policy.
[Client certificates](../tls/README.md#client-certificates)

An empty `tls::config::alpn` on the connection or listener uses `{"pace-quic"}`. For SNI virtual hosts, set
`alpn` explicitly on each target before calling `tls::add_server_name`. Each selected target supplies its own
ALPN list. Each identifier must be 1–255 bytes and the encoded list at most 65,535 bytes. The server selects the first protocol in its own list the client also offers. The handshake
fails if the lists have no overlap. Read the result with `connection::selected_protocol()`.

Use `quic::transport_options` for versions, the handshake and idle timeouts, Retry, address-validation tokens,
migration, multipath, receive DATAGRAM limits, qlog, flow-control windows and stream limits, and acknowledgement
frequency. A connection or listener copies its configuration on
construction. Copies of the transport options share the client address-validation token cache.

### `transport_options`

```cpp
struct transport_options
{
    std::vector<version> versions{version::v1, version::v2};
    std::optional<version> initial_version;
    std::optional<std::chrono::milliseconds> handshake_timeout = std::chrono::seconds(10);
    bool require_retry = false;
    std::shared_ptr<token_cache> tokens = std::make_shared<token_cache>();
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);
    bool active_migration = true;
    std::optional<std::uint32_t> initial_max_path_id;
    std::size_t max_datagram_frame_size = 65527;
    std::optional<trace::qlog> qlog;
    // Added in 1.1.
    std::uint64_t initial_max_data = 4 * 1024 * 1024;
    std::uint64_t initial_max_stream_data = 256 * 1024;
    std::uint64_t max_data_window = 16 * 1024 * 1024;
    std::uint64_t max_stream_data_window = 1024 * 1024;
    std::uint64_t initial_max_streams_bidi = 64;
    std::uint64_t initial_max_streams_uni = 64;
    std::optional<std::chrono::microseconds> min_ack_delay = std::chrono::milliseconds(1);
    bool request_ack_frequency = false;
    std::optional<std::chrono::milliseconds> keep_alive{};
    // Added in 1.1.1.
    std::size_t assume_peer_max_datagram_frame_size = 0;
    // Added in 1.5.0.
    std::size_t max_queued_datagrams = 128;
    datagram_overflow receive_overflow = datagram_overflow::drop_newest;
    std::size_t max_queued_datagram_bytes = std::size_t{8} * 1024 * 1024;
};
```

An aggregate: set the fields with designated initializers, in this order, or assign them. Invalid values throw
`std::invalid_argument` when a connection or listener is created, not when they are assigned.

| Field | Type | Default | Meaning |
|:--|:--|:--|:--|
| `versions` | `std::vector<version>` | `{version::v1, version::v2}` | Versions offered (client) or accepted (server), in preference order: one, or two different ones |
| `initial_version` | `std::optional<version>` | empty: `versions.front()` | Version of a client's first Initial packet; must be in `versions` |
| `handshake_timeout` | `std::optional<std::chrono::milliseconds>` | 10 s | Bounds a client handshake, where expiry throws `timed_out`, and on a server each incoming handshake from the client's first Initial, where expiry abandons the connection before `accept()` sees it. Empty: only the idle timeout and the enclosing boundary bound the handshake. Must be positive |
| `require_retry` | `bool` | `false` | Server: answer each new client with a Retry to validate its address first, at the cost of a round trip |
| `tokens` | `std::shared_ptr<token_cache>` | a new cache | Client: where address-validation tokens are kept for later connections to the same server. Copies of the options share it. Null keeps no tokens |
| `idle_timeout` | `std::optional<std::chrono::milliseconds>` | 30 s | Close a connection after this long without activity (`max_idle_timeout`); the peer's shorter value wins. Empty: no idle timeout from this endpoint. Positive and at most a year |
| `active_migration` | `bool` | `true` | Whether the peer may move the connection to a new address. `false` sends `disable_active_migration` |
| `initial_max_path_id` | `std::optional<std::uint32_t>` | empty: no multipath | Offer multipath QUIC (RFC 10069) with this initial path ID limit; 0 negotiates path 0 only. At most 8 |
| `max_datagram_frame_size` | `std::size_t` | 65527 | Largest incoming DATAGRAM frame in bytes, including framing; 0 does not offer DATAGRAM. At most 65527 |
| `qlog` | `std::optional<trace::qlog>` | empty: no qlog | Write a qlog trace for every connection through this destination, whatever the policies |
| `initial_max_data` | `std::uint64_t` | 4 MiB | Stream bytes the peer may send on the whole connection before this endpoint grants more (`initial_max_data`). Also bounds what this endpoint buffers for sending across its streams, unacknowledged data included. At least 1200 and at most `max_data_window` |
| `initial_max_stream_data` | `std::uint64_t` | 256 KiB | Bytes the peer may send on each stream before this endpoint grants more (`initial_max_stream_data_bidi_local`, `_bidi_remote` and `_uni`). Also bounds what one stream buffers for sending. At least 1200 and at most `max_stream_data_window` |
| `max_data_window` | `std::uint64_t` | 16 MiB | How far the connection receive window may grow while the application reads as fast as data arrives. At most 2^62 − 1 |
| `max_stream_data_window` | `std::uint64_t` | 1 MiB | How far each stream's receive window may grow, as `max_data_window`. At most 2^62 − 1 |
| `initial_max_streams_bidi` | `std::uint64_t` | 64 | Bidirectional streams the peer may open at first (`initial_max_streams_bidi`); each one that closes lets it open another. At most 2^60 |
| `initial_max_streams_uni` | `std::uint64_t` | 64 | Unidirectional streams the peer may open at first (`initial_max_streams_uni`), as above. At most 2^60 |
| `min_ack_delay` | `std::optional<std::chrono::microseconds>` | 1 ms | Advertised `min_ack_delay`: the peer may then ask this endpoint to acknowledge more or less often. Empty: not advertised, and ACK_FREQUENCY or IMMEDIATE_ACK from the peer is a `PROTOCOL_VIOLATION`. Positive and at most 25 ms |
| `request_ack_frequency` | `bool` | `false` | Ask a peer that advertised `min_ack_delay` to acknowledge less often while the congestion window holds many packets; see [Acknowledgement frequency](#acknowledgement-frequency) |
| `keep_alive` | `std::optional<std::chrono::milliseconds>` | empty: no keep-alive | Once the handshake completes, send a PING whenever nothing has arrived from the peer for this long, so that an idle connection stays open and the NAT binding of its active path stays fresh (other multipath paths get none). An unanswered PING is followed by no other until a packet arrives (probe timeouts retransmit it), so the idle timeout still closes a connection whose peer has gone. With an idle timeout (the shorter of both ends'), PINGs go at least every half of it. Positive and at most a year |
| `assume_peer_max_datagram_frame_size` | `std::size_t` | 0 | Outgoing frame limit including framing if the peer omits the parameter. 0 disables the assumption. At most 65527 |
| `max_queued_datagrams` | `std::size_t` | 128 | Number of queued messages in each direction, 1 to 65535 |
| `receive_overflow` | `datagram_overflow` | `drop_newest` | Discard new arrivals or choose `drop_oldest` to evict older messages |
| `max_queued_datagram_bytes` | `std::size_t` | 8 MiB | Positive limit on queued payload bytes in each direction |

```cpp
using namespace std::chrono_literals;

pace::quic::transport_options options{
    .versions = {pace::quic::version::v2, pace::quic::version::v1},
    .handshake_timeout = 5s,
    .idle_timeout = 2min,
    .initial_max_path_id = 2,
};
options.max_datagram_frame_size = 0; // Do not offer DATAGRAM.
// A long, fast path: let a stream carry 4 MiB per round trip.
options.initial_max_stream_data = 4 * 1024 * 1024;
options.max_stream_data_window = 16 * 1024 * 1024;
options.initial_max_data = 16 * 1024 * 1024;
options.max_data_window = 64 * 1024 * 1024;
```

HTTP/3 takes a whole `quic::transport_options` (`http::client_options::http3_transport`,
`http3::client_options::transport` and `http::http3_listen_options::transport`), so these fields reach it unchanged.

### Timeouts

Coroutine members take no timeout parameter. Three limits apply:

- `transport_options::handshake_timeout` bounds the handshake of `connect`, `connect_early`, `connect_early_batch`
  and `quic::connect`. On a server it bounds each incoming handshake from the client's first Initial packet; a
  connection whose handshake expires is abandoned and never reaches `accept()`. It does not bound the wait for a new
  peer.
- Path validation in `add_path`, `rebind`, `migrate` and `hop_ports(ports, interval)` gives up after three probe
  timeouts (RFC 9000 section 8.2.4) with `std::errc::timed_out`, and the previous path stays usable. `switch_route`
  and `switch_ports` validate nothing.
- Every other wait (for a peer in `accept()`, for handshake confirmation, a connection ID or a path ID before a
  probe, for stream data, stream credit or a datagram) is bounded only by the enclosing boundary. Wrap the call in
  `with_deadline` or run it under `with_options`; expiry throws `std::errc::timed_out`.

The idle timeout closes a connection whose peer stays silent; its pending operations then fail. A peer that keeps
the connection alive but never acknowledges a packet that carries a given frame (STREAM data, CRYPTO data or a
control frame) cannot keep that frame in retransmission for good: once the frame has been declared lost 16 times,
over at least the idle timeout (30 s when it is shorter or empty) since its first loss, the connection closes with
NO_ERROR and its operations fail with `std::errc::timed_out`. On a lossy path loss detection retransmits a frame
within a round trip or two, so it is all but never lost that often over that long. Nor can a peer that keeps
sending packets of its own but acknowledges none of ours keep the connection: it closes the same way once ten
probe timeouts since the last new acknowledgment were each followed by packets from the peer, and at least the idle
timeout (30 s at the least) has passed without a new acknowledgment. Probe timeouts into silence neither count nor
end the run. The probe timeout doubles each time up to a minute, so the ten take at least about 1,000 probe
timeouts, a minute or so on a path with a 20 ms round trip, and at most about ten minutes while the peer sends at
least once a minute. A peer that goes quiet is left to the idle timeout, or waited for when there is none. A receiver repeats
an ACK frame in the packets it sends anyway until the peer has acknowledged one that carried it, so a lost ACK
does not leave the peer's probes unanswered. A peer that acknowledges only the oldest outstanding packet, one at a
time, makes progress as a slow reader does and meets neither bound; an application send timeout (as HTTP/3's
`send_timeout`) is the answer to that.

```cpp
using namespace std::chrono_literals;

pace::task<void> move_to(pace::quic::connection_base& connection, pace::udp::endpoint alternate)
{
    // Also bounds the wait for handshake confirmation and a spare connection ID.
    co_await pace::with_deadline(
        pace::deadline::after(5s), connection.migrate(connection.local_endpoint(), alternate)
    );
}
```

### `token_cache`

```cpp
class token_cache
{
public:
    token_cache();
    ~token_cache();
    token_cache(const token_cache&) = delete;
    token_cache& operator=(const token_cache&) = delete;
};
```

The address-validation tokens a client received in NEW_TOKEN frames, kept per server so that later connections can
skip a Retry round trip. Each token is used for one connection; the server sends a new one on every connection. A
PACE server accepts a token for 2 hours. Opaque, safe to share between connections and threads, and holds at most 64
tokens.
`transport_options::tokens` holds one by `std::shared_ptr`; set the same pointer in several option sets to share it.

### `connection_base`

```cpp
class connection_base
{
public:
    std::optional<version> negotiated_version() const noexcept;
    std::optional<tls::negotiated_parameters> negotiated() const noexcept;
    transport_statistics statistics() const;
    std::optional<path_statistics> statistics(std::uint32_t path_id) const;
    bool can_update_keys() const noexcept;
    bool reset_stream_at_supported() const noexcept; // Added in 1.1.
    void update_keys();
    void rotate_connection_id();
    udp::endpoint local_endpoint() const;
    udp::endpoint remote_endpoint() const;
    std::vector<udp::endpoint> preferred_addresses() const;
    bool multipath_negotiated() const noexcept;
    void increase_max_path_id(std::uint32_t limit);
    std::vector<std::uint32_t> validated_paths() const;
    void set_path_backup(std::uint32_t path_id, bool backup = true);
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote);
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote, unsigned interface_index);
    task<void> rebind(udp::endpoint local);
    task<void> hop_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval);
    task<void> migrate(udp::endpoint local, udp::endpoint remote);
    // Added in 1.1.
    task<void> switch_route(udp::endpoint local, udp::endpoint remote, std::chrono::milliseconds linger);
    task<void> switch_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval,
                            std::chrono::milliseconds linger);
    connection_base(connection_base&&) noexcept;
    connection_base& operator=(connection_base&&) noexcept;
    ~connection_base();
    connection_base(const connection_base&) = delete;
    connection_base& operator=(const connection_base&) = delete;

    task<void> connect(udp::endpoint peer, std::string expected_name);
    task<stream> connect_early(udp::endpoint peer, std::string expected_name, std::span<const std::byte> request);
    task<std::vector<stream>> connect_early_batch(udp::endpoint peer, std::string expected_name,
                                                  std::vector<std::vector<std::byte>> requests,
                                                  early_fin end = early_fin::keep_open);
    bool resumed() const noexcept;
    bool ech_accepted() const noexcept;
    bool early_data_accepted() const noexcept;
    std::size_t max_datagram_size() const;
    void send_datagram(std::span<const std::byte> data);
    task<std::vector<std::byte>> receive_datagram();
    task<datagram_receipt> receive_datagram(std::span<std::byte> output);
    datagram_statistics datagrams() const;
    task<stream> open_stream(stream_type type = stream_type::bidirectional);
    task<stream> accept_stream();
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    std::string server_name() const;
    const crypto::certificate_chain& peer_certificates() const noexcept;
    bool is_open() const noexcept;
    void close(std::uint64_t application_error = 0) noexcept;
    std::optional<std::uint64_t> peer_transport_error() const noexcept;
    std::optional<std::uint64_t> peer_application_error() const noexcept;
};
```

The policy-independent part of a client or accepted connection. Every `basic_connection<Policies>` derives from it,
so code that does not depend on the policies can take a `connection_base&`. It is created only through
`basic_connection`. Move-only. A moved-from connection may only be destroyed, assigned to, or asked `context()`,
`is_open()`, `negotiated()`, `server_name()` or `close()`.

`peer_certificates()` returns the peer's DER chain, leaf first, after authentication. The connection owns the chain.

- `connect(peer, expected_name)` performs the handshake with `peer` and verifies the server certificate
  against `expected_name`, which is independent of the network address. By default, clients send SNI for DNS names and omit it
  for IP addresses. A DNS name must match a DNS subject alternative name. An IPv4 or IPv6 literal must match
  an IP subject alternative name. A name
  containing NUL and port 0 are rejected, and so is an empty name unless the TLS configuration sets
  `allow_empty_peer_name` with a pin or `verify_peer`, which then authenticates the server alone, or
  `insecure_skip_verify`, as for [TLS](../tls/README.md). `transport_options::handshake_timeout` and the
  enclosing boundary bound the handshake. A connection whose `connect()` failed is closed.
- `connect_early(peer, expected_name, request)` and `connect_early_batch(peer, expected_name, requests, end)` connect
  like `connect()` and send replay-safe requests in 0-RTT; see [Transport](#transport).
- `resumed()`, `ech_accepted()` and `early_data_accepted()` report whether the handshake resumed a session, used ECH
  and had its early data accepted.
- `server_name()` returns an owned copy of the SNI. The server sees the name the client requested, including
  the original spelling when a wildcard virtual host matched. The client sees the SNI it offered. Both see the
  inner name when ECH was accepted. The result is empty before handshake completion, on a moved-from connection
  or if the client sent no SNI. Set `tls::config::server_name` to override the client's SNI or to an empty
  string to suppress it. Certificate verification still uses `expected_name`.
- `negotiated_version()` returns the QUIC version in use, or `std::nullopt` before the handshake.
- `negotiated()` returns the [TLS parameters](../tls/README.md#negotiated-parameters) of the completed handshake.
  The TLS version is always TLS 1.3. The result includes the IANA cipher suite number and key exchange group.
  `peer_signature` is empty on resumption or if the peer sent no certificate. Before handshake completion
  and on a moved-from connection, `negotiated()` returns `std::nullopt`.
- `open_stream(type)` opens a stream, waiting while the peer's stream limit is reached. Opening a stream sends
  nothing: the peer sees it when its first data or FIN arrives.
  PACE recycles bidirectional and unidirectional stream slots separately. It advertises freed slots together
  with a single `MAX_STREAMS` frame when the peer has half its initial allowance or less left to open, or
  when `STREAMS_BLOCKED` reports the current limit.
- `accept_stream()` waits for the next stream the peer opened. A stream becomes visible when its first data or FIN
  arrives; arrival order across streams is not an ordering guarantee.
- `max_datagram_size()`, `send_datagram(data)` and `receive_datagram()` carry unreliable DATAGRAM messages; see
  [Transport](#transport) for limits and errors.
- `statistics()` returns a `transport_statistics` snapshot; `statistics(path_id)` returns one path's
  `path_statistics`, or `std::nullopt` for an unknown, validating or abandoned path.
- `can_update_keys()`, `update_keys()` and `rotate_connection_id()` start a key update and switch to a fresh
  connection ID the peer issued.
- `reset_stream_at_supported()` is true once the peer's transport parameters advertised `reset_stream_at`, so that
  `stream::reset_at()` may keep a nonzero reliable size.
- `local_endpoint()` and `remote_endpoint()` return the local and peer addresses of the active path.
  `preferred_addresses()` returns the server's authenticated preferred addresses, in local-family preference order.
- `multipath_negotiated()`, `increase_max_path_id(limit)`, `validated_paths()`, `set_path_backup(path_id, backup)`
  and `add_path(local, remote[, interface_index])` manage multipath paths; see
  [Multipath negotiation and validation](#multipath-negotiation-and-validation).
- `rebind(local)`, `migrate(local, remote)` and `hop_ports(ports, interval)` move a client's connection after
  validating the new route; `switch_route(local, remote, linger)` and `switch_ports(ports, interval, linger)` move it
  without validation. See [Connection migration and NAT rebinding](#connection-migration-and-nat-rebinding) and
  [Switching routes without validation](#switching-routes-without-validation).
- `selected_protocol()` returns the negotiated ALPN protocol, or an empty string before the handshake.
- `is_open()` is false after `close()`, after a connection failure, once the owning context has stopped and for a
  moved-from connection.
- `close(application_error)` queues CONNECTION_CLOSE with `application_error`, best effort. It discards
  unacknowledged output, invalidates every stream of the connection and wakes their pending operations. There is no
  graceful drain. The packet is written when the owning context next runs, so a context that stops right after
  `close()` (for example a `pace::run` entry that returns) may never send it, and the peer then waits for its idle
  timeout. Closing one accepted connection leaves the listener's other connections running.
- `peer_transport_error()` and `peer_application_error()` return the error code of the CONNECTION_CLOSE the peer
  sent, and `std::nullopt` if it sent none (the connection is open, was closed locally, idled out or was reset).
  At most one of them has a value. `peer_application_error()` is the code the peer's application passed to its
  `close(application_error)`. `peer_transport_error()` is a QUIC transport error code (RFC 9000 section 20.1) from
  the peer's QUIC stack; 0x100 to 0x1ff carry a TLS alert. Pending operations still fail with
  `connection_aborted`; ask these afterwards for the reason.

### `basic_connection` and `connection`

```cpp
template <class Policies = default_policies>
class basic_connection : public connection_base
{
public:
    basic_connection(io_context& io, const tls::config& config, const transport_options& options = {});
    basic_connection(io_context& io, const tls::config& config, typename Policies::packet_transform transform,
                     const transport_options& options = {});
    basic_connection(io_context& io, const tls::config& config, io::injected port,
                     const transport_options& options = {})
        requires injected_io<Policies>;
    basic_connection(io_context& io, const tls::config& config, io::injected port,
                     typename Policies::packet_transform transform, const transport_options& options = {})
        requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
        requires injected_io<Policies>;
    typename Policies::congestion_control& congestion(std::uint32_t path_id = 0);
};

using connection = basic_connection<>;
```

A client connection, or a connection returned by `basic_listener::accept()`, whose transport behaviour is chosen by
`Policies`, a [`policy_set`](#policies). The other members are those of `connection_base`.

- `basic_connection(io, config, options)` creates an unconnected client on `io`, bound to an ephemeral UDP port, with
  ALPN `{"pace-quic"}` if `config` sets none. `config` must be the client TLS configuration. Both configurations are
  copied. The other constructors also take a packet transform, an application-owned port, or both.
- `inject(payload, peer, info)` feeds one received datagram from the application-owned port.
- `congestion(path_id)` returns the congestion controller of path `path_id`, path 0 by default, for example to select
  an algorithm with `cc::select::use<>()`. Paths added later start from a default-constructed controller, so choose
  the algorithm in the policy to apply it to every path. Throws `std::invalid_argument` unless the path is
  validated: for an unknown or abandoned path, and for one that is still validating, which has no controller yet.
  [Lifetime and ownership](#lifetime-and-ownership) says when the reference is invalidated.

### `stream`

```cpp
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    ~stream();
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    std::uint64_t id() const noexcept;
    bool received_early_data() const noexcept;
    bool is_unidirectional() const noexcept;
    bool is_local() const noexcept;
    io_context& context() const noexcept;
    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    void close() noexcept;

    task<void> drain();
    task<void> drain_to(std::uint64_t max_pending);
    void finish_write();
    void stop_sending(std::uint64_t application_error = 0);
    void reset(std::uint64_t application_error = 0) noexcept;
    void reset_at(std::uint64_t application_error, std::uint64_t reliable_size); // Added in 1.1.
    std::optional<std::uint64_t> peer_reset() const noexcept;
    std::optional<std::uint64_t> peer_stop() const noexcept;
};
```

**`close()` is abortive.** `stream::close()` is `reset(0)`, not a graceful end: it abandons both directions and
discards every written byte the peer has not acknowledged. Generic code written against `pace::byte_stream` that
calls `close()` when it is done cuts a QUIC stream short. To deliver everything, call `finish_write()` (or
`shutdown_write()`), then `co_await drain()`, and read to the peer's FIN before the handle goes.

One stream of a connection. Move-only. A stream handle keeps its connection's state alive. A `quic::stream` is a
[`pace::byte_stream`](../net/README.md#byte_stream): it reads and writes `std::byte` spans (text goes through
[`pace::as_bytes` and `pace::as_writable_bytes`](../net/README.md#as_bytes-as_writable_bytes-and-as_string_view)), and
`tls::stream` can run over a bidirectional one. The class is the same for every policy set.

- `id()` is the QUIC stream ID, 0 for a moved-from stream; `is_unidirectional()` and `is_local()` (this endpoint
  opened it) are derived from it. `context()` is the owning `io_context`; a moved-from stream still reports it.
- `received_early_data()` is true if the peer delivered bytes on this stream in 0-RTT packets.
- `read_some(buffer)` waits for at least one byte and returns the number read. It returns 0 only at the peer's FIN,
  or immediately for an empty buffer. A reset stream or failed connection is an error, not 0.
- `write_all(bytes)` completes when the transport has accepted every byte, applying flow-control backpressure. It
  does not mean the peer has received or acknowledged them. The bytes are borrowed: keep them alive until the
  task completes.
- `shutdown_write()` is `finish_write()` in the form `pace::byte_stream` requires: it queues FIN and completes at
  once.
- `close()` is `reset()` with application error 0, in the form `pace::byte_stream` requires: it abandons both
  directions at once, discards written data the peer has not acknowledged and wakes pending operations. It is not a
  graceful close; see the note above. It does nothing on a moved-from stream.
- `drain()` waits until the peer acknowledges queued payload bytes. FIN is tracked separately.
- `drain_to(max_pending)` waits until at most that many payload bytes remain after the contiguous
  acknowledged prefix. This includes unsent data and bytes acknowledged beyond a gap. Zero is
  equivalent to `drain()`. Cancellation stops the wait and leaves the stream usable. A send reset
  cancels the wait. To limit a single writer to 256 KiB of backlog, call
  `co_await stream.drain_to(128 * 1024)` before each write of at most 128 KiB. This does not reserve
  space or change flow control, congestion control or stream scheduling.
- Each stream can occupy up to eight ready slots for fresh 1-RTT STREAM frames. As each frame leaves,
  the next frame from that stream joins the tail. Short streams and DATAGRAMs can interleave with bulk
  transfers. This preserves stream order, retransmission priority and stream and connection byte limits.
  When several streams have filled the ready queue, a pair of DATAGRAMs can take a turn after eight
  frames. Further datagrams join the tail. This preserves datagram enqueue order, without making delivery reliable.
  Rotation is by frame. It guarantees neither equal bandwidth nor reserved credit for new streams.
- `finish_write()` queues FIN on the sending direction. The receive direction stays usable.
- `stop_sending(application_error)` queues STOP_SENDING, discards unread data and returns connection flow-control
  credit. On a bidirectional stream you can still write and call `finish_write()`. A pending `read_some()` and
  later reads fail with `std::system_error` carrying `std::errc::operation_canceled`. The first call supplies the
  error code. Subsequent calls do nothing. If a FIN or reset has already arrived, the call leaves buffered data
  and any reliable reset prefix intact. Calling it on a send-only stream throws `std::logic_error`.
- `reset(application_error)` abandons the stream with `application_error` and wakes its pending operations.
  It discards unread data and returns its connection flow-control credit immediately, even if the peer has sent FIN
  and the application keeps the handle. It also discards written data the peer has not acknowledged: no STREAM
  frame is sent or retransmitted after the RESET_STREAM, and the stream's share of the connection's send buffer is
  free at once. A sending direction whose data and FIN were all acknowledged is complete and is not reset.
- `reset_at(application_error, reliable_size)` abandons only the sending direction but still delivers its first
  `reliable_size` bytes: a RESET_STREAM_AT frame ([draft-ietf-quic-reliable-stream-reset-11](https://www.ietf.org/archive/id/draft-ietf-quic-reliable-stream-reset-11.html)).
  Those bytes are retransmitted until acknowledged and the peer reads them before it sees the reset; written data
  beyond them is discarded and its share of the send buffer is free at once. The receiving direction stays usable,
  and writes fail with `operation_canceled`. A later call may only lower `reliable_size`; `reset()`, or a
  STOP_SENDING from the peer, lowers it to 0. `reliable_size` 0 sends RESET_STREAM. It throws
  `std::invalid_argument` if `reliable_size` exceeds the bytes written, `std::logic_error` on the receive-only side
  of a unidirectional stream, and `std::system_error(operation_not_supported)` for a nonzero `reliable_size` when
  the peer did not advertise `reset_stream_at` (`connection_base::reset_stream_at_supported()`). PACE always
  advertises it: a peer's RESET_STREAM_AT delivers the reliable bytes to `read_some()`, and only then does
  `peer_reset()` report the code and reads fail.
- `peer_reset()` returns the application error code of the RESET_STREAM with which the peer abandoned its sending
  direction, and `peer_stop()` that of the STOP_SENDING with which it refused further data; each is `std::nullopt`
  until that frame arrives. Reads after the first and writes after the second fail with `operation_canceled`.
- The destructor releases the handle without waiting. After `finish_write()`, queued data is still delivered while
  the connection stays open; without `finish_write()`, the stream is reset with code 0 in both directions and its
  unacknowledged data is discarded, as by `reset()`.

Reading the sending-only side of a unidirectional stream, writing its receive-only side, and writing after
`finish_write()` are errors. A moved-from stream may only be destroyed, assigned to, or asked `context()` or
`close()`.

`reset(application_error)` can send an application error in both stream directions.

### `listener_base`

```cpp
class listener_base
{
public:
    ~listener_base();
    listener_base(const listener_base&) = delete;
    listener_base& operator=(const listener_base&) = delete;

    udp::endpoint set_preferred_address(udp::endpoint local);
    udp::endpoint add_port(udp::endpoint local);
    udp::endpoint local_endpoint() const;
    io_context& context() const noexcept;
    bool is_open() const noexcept;
    void close() noexcept;
};
```

The policy-independent part of a listener: a bound UDP socket that accepts QUIC connections. Every
`basic_listener<Policies>` derives from it. Not copyable or movable; it must outlive its accepted connections.

- `set_preferred_address(local)` binds a second, explicitly addressed UDP port and advertises it as the preferred
  address on future handshakes. It returns the bound address. See
  [Connection migration and NAT rebinding](#connection-migration-and-nat-rebinding).
- `add_port(local)` binds another UDP socket that feeds this listener, new handshakes included, and returns its
  address; see [Connection migration and NAT rebinding](#connection-migration-and-nat-rebinding).
- `local_endpoint()` returns the bound address of the first socket, with the port the system chose for port 0.
- `is_open()` is false after `close()`, after an engine failure and once the owning context has stopped.
- `close()` cancels a pending `accept()` and invalidates every connection accepted on this listener. The
  destructor calls it.

### `basic_listener` and `listener`

```cpp
template <class Policies = default_policies>
class basic_listener : public listener_base
{
public:
    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   const transport_options& options = {});
    basic_listener(io_context& io, const tls::config& config, io::injected port,
                   const transport_options& options = {})
        requires injected_io<Policies>;
    basic_listener(io_context& io, const tls::config& config, io::injected port,
                   typename Policies::packet_transform transform, const transport_options& options = {})
        requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
        requires injected_io<Policies>;

    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   typename Policies::connection_id issuer, const transport_options& options = {});
    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   typename Policies::connection_id issuer, typename Policies::packet_transform transform,
                   const transport_options& options = {});

    task<basic_connection<Policies>> accept();
};

using listener = basic_listener<>;
```

A listener whose accepted connections use `Policies`. The other members are those of `listener_base`.

- `basic_listener(io, local, config, options)` binds `local` immediately and starts receiving. `config` must supply
  the server certificate. Both configurations are copied. An IPv6 endpoint is bound IPv6-only. The other
  constructors take an application-owned port instead of `local`, a connection ID issuer, a packet transform, or a
  combination.
- `inject(payload, peer, info)` feeds one received datagram from the application-owned port.
- `accept()` returns the next connection whose handshake has completed; nothing bounds the wait for a new peer
  except the enclosing boundary. The listener runs handshakes concurrently, so a slow or silent peer cannot delay
  the connections behind it, and a failed or expired handshake (certificate, ALPN or timeout) never reaches
  `accept()`. Only one `accept()` may be outstanding.
- A listener holds at most 256 handshakes in progress and 256 completed connections that `accept()` has not taken.
  Once 64 handshakes from unvalidated addresses are in progress, or either limit is reached, a new client is first
  sent a Retry to validate its address, as `require_retry` does for every client. A client with a validated address
  that still finds no room is refused with CONNECTION_REFUSED, unless the address group (an IPv4 address or an IPv6
  /64) holding the most handshakes holds more than the client's own group would; then that group's oldest
  handshake is closed to make room.
- A handshake that fails before the client's address is validated is answered with at most one CONNECTION_CLOSE
  and leaves no closing state. Other closed connections keep closing state for three probe timeouts, at most 4,096
  of them per listener; beyond that, and for a connection that timed out idle while the application still holds a
  handle, later packets from the peer are answered with a stateless reset. The limit bounds memory, not service:
  clients that validate their addresses and then close, or a peer with a long probe timeout, can fill it within
  that window, and connections closed meanwhile fall back to stateless resets.
- An exception from the connection ID issuer or the packet transform while the listener handles a datagram drops
  that datagram. The listener keeps running.

### `listener_group_options` and `worker_routing`

```cpp
enum class worker_routing { kernel, forwarding };

struct listener_group_options
{
    bool kernel_routing = true;
    bool single_socket = false;
    bool balance_initial = false;
};
```

| Field | Default | Meaning |
|:--|:--|:--|
| `kernel_routing` | `true` | Linux: load the eBPF program that steers datagrams to their worker's socket. False: forward in the process |
| `single_socket` | `false` | Bind one socket, on the first worker, which receives and sends for every worker. Always the case without `SO_REUSEPORT` (Windows) |
| `balance_initial` | `false` | Prefer a less busy worker for new client Initials when Linux kernel routing is active |

With this option enabled, a client destination ID that names no worker goes to the worker with the fewest
assigned connections. The receiving worker wins ties. Counts include queued handshakes. Retransmissions and
subsequent 0-RTT packets for the same initial ID go to the same worker. The first flight may need in-process
forwarding. Established connections stay on their workers. Counts do not measure traffic volume or CPU time.
Single-socket groups and groups without kernel routing keep their usual distribution.

`worker_routing::kernel`: the eBPF program steers datagrams (a datagram it cannot place is still forwarded).
`worker_routing::forwarding`: the receiving worker hands datagrams to their owner.

### `listener_group_base`

```cpp
class listener_group_base
{
public:
    ~listener_group_base();
    listener_group_base(const listener_group_base&) = delete;
    listener_group_base& operator=(const listener_group_base&) = delete;

    std::size_t size() const noexcept;
    udp::endpoint local_endpoint() const;
    worker_routing routing() const noexcept;
    std::string routing_diagnostic() const;
    std::uint64_t forwarded_datagrams() const noexcept;
    std::uint64_t dropped_datagrams() const noexcept;
};
```

The policy-independent part of a listener group. Not copyable or movable. Every member is thread-safe.

- `size()` is the number of workers, one listener each.
- `local_endpoint()` returns the bound address, with the port the system chose for port 0.
- `routing()` reports how datagrams reach their worker; `routing_diagnostic()` why the kernel does not route them
  (for example `eBPF socket selection unavailable, datagrams are forwarded in the process: bpf(BPF_MAP_CREATE):
  Operation not permitted`), or an empty string when it does.
- `forwarded_datagrams()` counts the datagrams one worker received and handed to another, and
  `dropped_datagrams()` those lost between workers: a worker's forwarding queue was full, or a relay worker's packet
  found the single socket closed.

### `basic_listener_group` and `listener_group`

```cpp
template <class Policies = default_policies>
class basic_listener_group : public listener_group_base
{
public:
    basic_listener_group(runtime& workers, udp::endpoint local, const tls::config& config,
                         const transport_options& options = {}, const listener_group_options& group = {});
    basic_listener_group(runtime& workers, udp::endpoint local, const tls::config& config,
                         typename Policies::connection_id issuer, const transport_options& options = {},
                         const listener_group_options& group = {});

    basic_listener<Policies>& operator[](std::size_t worker);
};

using listener_group = basic_listener_group<>;
```

- The constructors bind `local` on every worker of `workers` (the first worker resolves port 0) and start
  receiving; see [Listener groups](#listener-groups). Each copies both configurations; every worker copies
  `issuer`. Construct and destroy a group while the runtime is not running, before `run()` and after it returns;
  destroying it closes every listener.
  `Policies::packet_io` must be `io::udp_socket` (a compile-time error otherwise). They throw
  `std::invalid_argument` for more than 256 workers or connection IDs longer than 19 octets, and `std::system_error`
  when a bind fails.
- `operator[](worker)` returns the listener of worker `worker`, a `basic_listener<Policies>` with every member of
  one, to use on `workers.context(worker)` only. It throws `std::out_of_range` for `worker >= size()`.

### Statistics

```cpp
enum class ecn_state { idle, testing, unknown, capable, failed };

struct path_statistics
{
    std::uint32_t path_id{};
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    std::size_t path_mtu{};
    ecn_state ecn{};
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    bool local_backup{}, peer_backup{};
};

struct transport_statistics
{
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    std::size_t path_mtu{};
};
```

Snapshots returned by `statistics()`. Window and flight size are in bytes, pacing rate in bytes per second and
`path_mtu` in UDP payload bytes. `transport_statistics` reports RTT, congestion and MTU of the active path and
traffic summed over all paths. `path_statistics` reports one path, including the standby status advertised by this
endpoint (`local_backup`) and by its peer (`peer_backup`). `ecn_state` follows RFC 9000 section 13.4.2: `idle`
before any marked packet, `testing` while marked packets wait for the peer's counts, `unknown` when the
acknowledgments do not yet show whether marks arrive, `capable` once validated and `failed` when marking stopped.
All members are value-initialized.

## Policies

A policy set is a struct whose member types choose the transport behaviour of `basic_connection` and
`basic_listener`. Derive from `default_policies` and replace the members you need. Include
`<pace/quic/custom_policies.hpp>` in the translation units that construct or use connections and listeners with a
set other than `default_policies`.

```cpp
struct default_policies
{
    using congestion_control = cc::cubic;
    using packet_transform = transform::identity;
    using packet_io = io::udp_socket;
    using connection_id = cid::random;
    using path_control = path::standard;
    using scheduler = sched::min_rtt;
    using tracer = trace::none;
};
```

| Member | Concept | Default | Requirement |
|:--|:--|:--|:--|
| `congestion_control` | `cc::controller` | `cc::cubic` | Default-constructible, with `on_packet_sent`, `on_ack`, `on_loss` and `on_persistent_congestion` taking a `const cc::sample&`, and `const` `congestion_window()` and `pacing_rate()` returning `std::uint64_t` |
| `packet_transform` | `datagram_transform` | `transform::identity` | Copyable, with `bool encode(std::vector<std::byte>&)` and `bool decode(std::vector<std::byte>&)` |
| `packet_io` | `datagram_port` | `io::udp_socket` | `io::injected`, or a socket type with the shape of `udp::socket` |
| `connection_id` | `connection_id_generator` | `cid::random` | Copyable, with a `const` `operator()` returning a `std::vector<std::byte>` |
| `path_control` | `path_policy` | `path::standard` | Default-constructible, with `accept`, `initially_backup` and `abandon_after_pto` as in `path::standard` |
| `scheduler` | `path_scheduler` | `sched::min_rtt` | Default-constructible, with `operator()` taking `std::span<const sched::path_candidate>` and returning a path ID |
| `tracer` | `packet_tracer` | `trace::none` | Default-constructible, with `packet(bool outgoing, std::size_t size)` |

`quic::policy_set<P>` holds when all seven members satisfy their concepts. `quic::injected_io<P>` holds when
`P::packet_io` is `io::injected`; it enables the injected-port constructors and `inject()`. `basic_connection` and
`basic_listener` check a set when they are instantiated, with one `static_assert` per requirement of each member, so
a wrong policy fails to compile with one message that names the member and the signature it lacks, for example
`QUIC scheduler: needs an operator()(std::span<const sched::path_candidate>) returning the std::uint32_t ID of one
candidate`; a missing member type is named too (`QUIC policies: missing member type ...`). A set that still declares
a member `trace` is rejected with a message pointing to `tracer` and `transport_options::qlog`. There is no silent
fallback to a default. [Customization points](../customization-points.md) shows a minimal implementation of every
member.

### Congestion control

One controller is default-constructed per path, and all calls run on the connection's context. The optional members
below are checked when present, and a wrong signature fails to compile:

- `void on_ecn_ce(const cc::sample&)` receives an ECN congestion signal; without it, `on_loss` is called instead.
- `void reset_path()` is called when the path's peer address changes; without it, the controller is replaced by a
  default-constructed one.
- `std::string_view state_name(cc::clock::time_point sent) const` names the state that qlog records for a packet.

Each event passes a `cc::sample`; `cc::clock` is `std::chrono::steady_clock`.

| Field | Meaning |
|:--|:--|
| `now` | When the event happened |
| `sent` | When the packet concerned was sent; for an ECN or persistent-congestion event, the newest such packet |
| `bytes` | The packet's size in bytes; 0 for ECN and persistent-congestion events |
| `in_flight` | Bytes in flight on the path after the event |
| `delivered` | Acknowledgments: total bytes the path has delivered, including this packet |
| `delivered_at_send` | Acknowledgments: `delivered` when this packet was sent |
| `delivery_rate` | Acknowledgments: bytes per second delivered while this packet was in flight |
| `rtt`, `latest_rtt` | Acknowledgments: the smoothed and the latest RTT; other events carry 333 ms, the RFC 9002 initial RTT |
| `ecn` | Acknowledgments and `on_ecn_ce`: validated ECT(0), ECT(1) and CE counts relative to the path's baseline |
| `application_limited` | Acknowledgments: whether the sender was application-limited when this packet was sent |
| `fresh_rtt` | On `on_ack`, true only for the packet that supplied a new RTT measurement. Defaults to true for individually constructed samples. |

Every event sets `now`, `sent`, `bytes` and `in_flight`; the other fields keep their defaults outside
acknowledgments. An ACK can trigger several `on_ack` calls, each with its own byte count. Only the largest
acknowledged packet can provide a new RTT observation, and only on its first acknowledgment
([RFC 9002 §5.1](https://www.rfc-editor.org/rfc/rfc9002.html#section-5.1)). CUBIC counts that observation
once when checking for a sustained increase in delay during slow start.

When a path has no bytes in flight, the next send starts a fresh delivery interval for the whole flight.
This keeps idle time out of rate samples after a direction change. A packet that bundles all queued frames
counts as application-limited. In startup, BBRv1 only tests for a bandwidth plateau on a new round that
is not application-limited and has at least 4,800 bytes in flight before acknowledgment or delivered since send.
The BBRv1 bandwidth maximum covers ten rounds with usable delivery samples. A lower application-limited
sample cannot evict an earlier peak. The first usable ACK advances the filter once per round, even
when other ACKs in that round arrived first.

CUBIC monitors the minimum RTT of successive flights during slow start. After eight acknowledged packets,
an increase of at least one eighth of the previous minimum (clamped to 4–16 ms) reduces growth to a quarter
for the rest of the round. If the minimum falls again, normal growth resumes. Otherwise congestion avoidance
begins on the next round. A window used below half capacity stops growing in congestion avoidance.
If the smoothed RTT exceeds the pre-queue minimum by more than the greater of that minimum and 50 ms,
the cubic clock pauses above the previous peak while Reno growth continues. When the path drains and
the sender has gone at least ten seconds and three smoothed RTTs without using half of the window, a
new flight starts with at most the initial window. Small replies alone cannot keep a large window open.

On ordinary loss, CUBIC reduces its window to 70% with a floor of two segments at the current
congestion avoidance epoch's segment size. This keeps room for two full packets when the path
supports larger datagrams. A loss never increases the window. Persistent congestion still
resets it to 2400 bytes.

BBRv1 limits packet conservation to the flight that entered recovery. Additional
losses still debit the window but do not postpone the end of that flight.

PACE provides `cc::cubic` (RFC 9438), `cc::new_reno` (RFC 9002 section 7) and `cc::bbr_v1` (BBR version 1).
`cc::select<Algorithms...>` holds one of its algorithms, the first by default, and forwards every hook to it.
`use<Algorithm>(args...)` replaces the current algorithm with a new one built from `args` and returns it.
`reset_path()` resets the current algorithm and keeps the choice. `state_name(sent)` returns the current algorithm's
state name, or an empty string if it has none, and `on_ecn_ce` falls back to `on_loss` for an algorithm without it.

### Packet transform, packet I/O and connection IDs

`transform::identity` sends and receives datagrams unchanged. A `datagram_transform` rewrites every outgoing
(`encode`) and incoming (`decode`) UDP payload in place; returning false drops it. Each socket of a connection or
listener holds its own copy.

`io::udp_socket` is `udp::socket`, a socket the connection or listener binds and owns. Another socket type satisfies
`datagram_port` when it can be constructed from an `io_context&` and a local `udp::endpoint` and has
`receive_from(std::span<std::byte>)` returning `task<udp::datagram>`, `send_to(std::span<const std::byte>,
udp::endpoint)` returning `task<std::size_t>`, `local_endpoint()` and `close()`. `local_endpoint()` is read once,
right after construction, so it must report the bound address by then.

```cpp
namespace pace::quic::io
{
struct injected
{
    using sender = std::function<task<std::size_t>(std::span<const std::byte>, udp::endpoint, udp::packet_info)>;
    udp::endpoint local;
    sender send;
    bool supports_ecn{}, dont_fragment{};

    static injected share(udp::socket& socket);
    udp::endpoint local_endpoint() const;
    void close() noexcept;
    task<std::size_t> send_to(std::span<const std::byte> data, udp::endpoint peer, udp::packet_info info = {});
};
}
```

`io::injected` is an application-owned UDP port. `local` is the port's bound address and its port must not be 0;
`send` sends one datagram and returns the bytes sent, borrowing the payload until its task completes.
`supports_ecn` says that `send` honours `packet_info::ecn`, and `dont_fragment` that the port sets don't-fragment,
which enables path MTU probes. A constructor given an empty `send` or port 0 throws `std::invalid_argument`.
`share(socket)` shares a bound `udp::socket` with application sends on its owning context; see
[Sharing an application-owned UDP socket](#sharing-an-application-owned-udp-socket). `send_to` sends through `send`
and throws `std::system_error` with `io_error` on a partial write. The application feeds received datagrams to
`inject()` on the owning context.

`cid::random` issues random 12-byte connection IDs. A `connection_id_generator` returns a new connection ID of 1 to
20 bytes on each call; all IDs of one listener must have the same length. `cid::quic_lb` issues routable IDs; see
[Routable connection IDs](#routable-connection-ids).

### Paths and scheduling

`path::standard` is the default path policy. Derive from it to replace one hook and keep the others:

- `bool accept(const udp::endpoint& local, const udp::endpoint& remote) const` decides whether to use a path; the
  transport still validates it. The default accepts every path.
- `bool initially_backup(std::uint32_t path_id, const udp::endpoint& local, const udp::endpoint& remote) const`
  decides whether a new multipath path starts as a standby path. The default returns false.
- `bool abandon_after_pto(std::uint32_t path_id, unsigned consecutive) const` decides whether to abandon a multipath
  path after `consecutive` probe timeouts without an acknowledgment. The default abandons after three.

A scheduler receives the candidates for the next packet as `std::span<const sched::path_candidate>`, never empty, and
returns the ID of one of them. A `path_candidate` has the path `id`, its `smoothed_rtt`, `ready_at` (a zero
`cc::clock::time_point` means writable now) and `backup`. Candidates are validated paths with available connection
IDs. `sched::min_rtt` prefers available paths over backups, then the earliest writable, then the lowest RTT.
`sched::primary_backup` sends on the lowest-numbered available path, and on backups only when no available path
remains.

### Packet tracing

A `packet_tracer` is called synchronously for every datagram sent (`outgoing` true) or received, with its size in
bytes. The default `trace::none` records nothing. qlog is not a policy: set `transport_options::qlog`.

```cpp
namespace pace::quic::trace
{
class qlog
{
public:
    using writer = std::function<void(std::string_view)>;
    using writer_factory = std::function<writer(std::string_view filename)>;
    using stream_factory = std::function<std::shared_ptr<std::ostream>(std::string_view filename)>;

    qlog() = default;
    explicit qlog(writer_factory open);
    static qlog directory(std::filesystem::path directory);
    static qlog streams(stream_factory open);
    writer open(std::string_view filename) const;
};
}
```

`trace::qlog` is the destination of qlog traces. Each connection opens one independent writer, which runs
synchronously on the connection's IO context with one JSON-SEQ record per call; the `std::string_view` is valid only
during that call. A writer that throws stops that connection's trace.

- `qlog()` writes one file per connection to the directory named by the `QLOGDIR` environment variable, if it is
  set and not empty.
- `qlog(open)` calls `open` once per connection with a suggested file name; an empty writer skips that connection.
- `directory(path)` writes one file per connection to `path`, which must exist. A file that already exists or
  cannot be created skips that connection.
- `streams(open)` writes to a fresh stream per connection, for example a `std::ostringstream` for in-memory traces;
  a null stream skips that connection.
- `open(filename)` returns the writer for one connection's trace, empty when nothing should be written.

## Functions

```cpp
listener listen(io_context& io, udp::endpoint local, const tls::config& settings,
                const transport_options& options = {});
listener listen(udp::endpoint local, const tls::config& settings, const transport_options& options = {});
```

Bind a listener, exactly like the `listener` constructor. The second form uses the current context and must be
called inside a running `io_context`.

```cpp
task<connection> connect(io_context& io, tls::config settings, udp::endpoint peer, std::string expected_name,
                         transport_options options = {});
task<connection> connect(tls::config settings, udp::endpoint peer, std::string expected_name,
                         transport_options options = {});
```

Create a client `connection` and complete `connection::connect()`. The task owns its configurations.
`options.handshake_timeout` bounds the handshake. The second form uses the current context.

The stream helpers of [`<pace/net/stream_io.hpp>`](../net/README.md#functions) (`pace::write`, `pace::read_exact`) also accept a
`quic::stream`.

## Errors

| Condition | Exception |
|:--|:--|
| Invalid argument: malformed or oversized ALPN, empty or NUL-containing name, port 0, stream type, an invalid `transport_options` value (when the connection or listener is created), an unknown, validating or abandoned path ID, an invalid port-hopping schedule, a negative route linger or an invalid QUIC-LB configuration | `std::invalid_argument` |
| Overlapping operation of the same kind, call from another context, operation before the handshake, wrong stream direction, write after FIN, migration on a server, a second preferred address, a preferred address on a listener group's listener | `std::logic_error` |
| Handshake timeout, path validation that gave up after three probe timeouts, a frame or packets the peer never acknowledged (see [Timeouts](#timeouts)), enclosing deadline | `std::system_error` with `std::errc::timed_out` |
| Connection, listener or context closed or stopped; cancellation | `std::system_error` with `std::errc::operation_canceled` |
| Peer closed the connection, idle timeout | `std::system_error` with `std::errc::connection_aborted` |
| TLS or QUIC failure: untrusted or mismatched certificate, no common ALPN, a protocol violation, or a path that cannot carry a 1,200-byte datagram | `std::system_error` with `std::errc::protocol_error` |
| DATAGRAM sending or reception disabled, multipath not negotiated, migration disabled by the peer, a second socket on an injected port | `std::system_error` with `std::errc::operation_not_supported` |
| DATAGRAM above `max_datagram_size()` | `std::system_error` with `std::errc::message_size` |
| DATAGRAM send queue full | `std::system_error` with `std::errc::no_buffer_space` |
| Path rejected by the path policy | `std::system_error` with `std::errc::permission_denied` |
| Path IDs exhausted | `std::system_error` with `std::errc::no_space_on_device` |
| UDP socket failure; a network or host that is unreachable before the peer has answered | `std::system_error` with the system error |

A policy set that does not satisfy `policy_set` is a compile-time error, not an exception.

A failure inside the shared UDP engine closes it and is reported to every operation on it. A server should catch
per-peer errors around `accept()` and the work on each connection so one peer cannot stop unrelated tasks.

A send error that describes the network or the host's buffers at that moment (`ENOBUFS`, `ENETUNREACH`,
`EHOSTUNREACH`, `EHOSTDOWN`, `ENONET`, `ENETDOWN`, `EADDRNOTAVAIL`, `EPERM`, `ECONNREFUSED` and their Windows
equivalents) does not close
an established connection. The datagram counts as lost: its frames are sent again, first after 1 ms and then after
twice the previous wait up to 128 ms while sends keep failing, and probe timeouts and the idle timeout decide the
connection's fate. On a client, such an error before the peer has answered at all (other than a shortage of
buffers) fails `connect()` at once with that error, as a TCP connect would. Any other send error on a client's
only socket closes the connection, and its operations report that error rather than `operation_canceled`. If the
socket keeps refusing datagrams of 1,200 bytes or less as too large for about 1.3 s, the path cannot carry QUIC and
the connection closes with NO_VIABLE_PATH (`protocol_error`).

With several validated multipath paths the backoff and the 1.3 s limit belong to the failing path. The scheduler
passes it over while it backs off, the other paths keep sending, and a path that cannot carry 1,200 bytes is
abandoned instead of closing the connection. A send error other than a shortage of buffers abandons the path at
once and moves its data to the others.

## Threads and concurrency

- Every member runs on the thread running the owning `io_context`; a call from
  elsewhere throws `std::logic_error`. Construct and destroy handles on that thread too, or while the context is
  not running.
- Per stream, one read and one write may be outstanding at a time. Per connection, one `connect()`, one open and
  one accept may be outstanding. Per listener, one `accept()`. A second operation of the same kind throws
  `std::logic_error`.
- A stream write queues as many packet-sized frames as stream credit, connection credit and local buffer space allow.
  A large write can use the space left by frames at the end of the send queue.
- Distinct streams progress independently and concurrently. All connections of a listener, and all streams of
  a connection, share one UDP socket.
- QUIC uses PACE UDP and cancellable `io_context` timers. On Linux, native UDP ports batch packets with
  `sendmmsg` and `recvmmsg` and attempt UDP segmentation and coalescing. One call can submit up to 64 datagrams across at most eight segmentation groups.
  Each group shares a peer, source and ECN marking. Its datagrams fit the current path MTU and have the same
  length except for an optional shorter final datagram. If the MTU falls while packets are queued, loss recovery
  repacketizes oversized data packets. PMTU probes travel individually. A probe can follow queued data when its pacing deadline arrives and its
  congestion window admits the probe. A flush error during stream drain fails the connection and wakes its waiters.
  Use `PACE_QUIC_UDP=mmsg` for only batching or `PACE_QUIC_UDP=single` for per-datagram I/O.
  Library callbacks never resume application code directly: continuations are queued on the context.
- Route changes invalidate unsubmitted data for the previous route and requeue its reliable frames. Queue
  backpressure follows the new route. Reliable data queued for a candidate is repacketized after activation.
  Pending path validation responses keep their original tuple while its UDP binding remains open. Loss recovery
  skips packets awaiting submission and rechecks the deadline at submission if a newer packet was acknowledged first.
- Initial CRYPTO fragments and standalone ACKs fit a 1,200-byte UDP payload including the Retry token.
  A standalone ACK omits the oldest ranges as needed. Repeated local size errors at that limit fail the
  handshake. A Version Negotiation restart discards deferred PTO probes from the previous attempt.
- Path MTU discovery starts an attempt when the writer submits its probe. A definitive local size error
  immediately narrows the search, while congestion-blocked probes return to the scheduler. QUIC keeps a bounded
  history of recent local packet-number gaps and uses the known portion for packet-threshold loss detection.
  An ACK that covers pruned history can still settle verified sends. ECN validation requires known history
  for every range in the ACK.
- Policy hooks (congestion controller, path policy, scheduler, tracer, transform, connection ID issuer) and qlog
  writers run synchronously on the owning context. If the congestion controller throws a standard exception
  while the UDP writer rechecks the window for a queued packet, that connection fails and its stream waiters
  wake with the connection error. The writer continues serving other connections on the socket.
  A `token_cache` may be shared across contexts.
- The listeners of a listener group run on their own workers. A datagram for another worker's connection crosses
  threads only through that worker's queue, at most 4,096 datagrams deep; beyond it datagrams are lost, as on a full
  socket buffer.

## Lifetime and ownership

- The `io_context` must outlive every listener, connection and stream on it.
- A `stream` holds a shared reference to its connection's state, and a connection to its UDP engine. Destroying a
  `connection` object therefore does not invalidate its streams. The transport is released with the last handle;
  if delivery matters, use `co_await stream.drain()` before dropping it, and keep the connection open
  until the peer has finished. A stream destroyed without `finish_write()` is reset with code 0 in both directions.
- `connection::close()` invalidates every stream of the connection. `listener::close()` and the listener's
  destructor invalidate every connection accepted on it, so keep the listener alive while its connections are in
  use.
- The reference returned by `congestion(path_id)` is invalidated when that path is abandoned, when the last handle
  to the connection is released, and, for path 0, when the peer's address changes and the controller has no
  `reset_path()`: the connection then replaces it with a fresh one. Fetch the reference again after a migration,
  NAT rebinding or path change instead of keeping it.
- `write_all()` and `read_some()` borrow their buffers until the task completes. `connect_early` copies its request
  before the call returns. An `io::injected::send` callback borrows its payload until its task completes.
- Connections and listeners copy their `tls::config` and `transport_options`; the copies share the options'
  `token_cache`.

## Limits and defaults

| Setting | Value |
|:--|:--|
| Handshake timeout (`transport_options::handshake_timeout`) | 10 s; empty: no handshake bound of its own |
| Idle timeout (`transport_options::idle_timeout`) | 30 s; empty: none from this endpoint |
| Keep-alive (`transport_options::keep_alive`) | Off; at most every half of the idle timeout when set |
| Path validation (`add_path`, `rebind`, `migrate`, `hop_ports`) | Three probe timeouts |
| Versions | `{version::v1, version::v2}` |
| Initial ALPN list | `{"pace-quic"}` |
| ALPN identifier / encoded list | 1–255 bytes / at most 65535 bytes |
| TLS version | 1.3 only |
| Client trust | System store by default |
| IPv6 listener | IPv6-only |
| Scoped IPv6 destinations | Preserved |
| DATAGRAM frame size / queue | 65,527 bytes / 128 messages and 8 MiB per direction by default |
| Multipath initial path ID limit | At most 8 |
| Address-validation tokens per `token_cache` | 64 |
| NEW_TOKEN token lifetime / uses / used tokens a listener remembers | 2 hours / 1 / 65,536 |
| Retry token lifetime | 30 s |
| Connection ID length (`cid::random`) | 12 bytes |
| Connection IDs issued to the peer | Its `active_connection_id_limit`, at most 4; each retired one is replaced |
| Closing connections a listener keeps state for | 4,096, each for three probe timeouts; then stateless resets |
| Retry after a failed UDP send | 1 ms, doubling to 128 ms |
| Losses of one frame before the connection closes | 16, over at least the idle timeout (at least 30 s) |
| Probe timeout backoff | Doubles each time, up to one minute (or one probe timeout, if longer) |
| Probe timeouts without an acknowledgment, from a peer that keeps sending, before the connection closes | 10 followed by packets from the peer (at least about 1,000 probe timeouts with the backoff), and at least the idle timeout (at least 30 s) without a new acknowledgment |
| Initial stream limits (`initial_max_streams_bidi`, `_uni`) | 64 and 64 |
| Advertised `min_ack_delay` / `max_ack_delay` | 1 ms / 25 ms |
| Workers of a listener group | 1 to 256; its connection IDs are the policy's plus one octet |
| Datagrams queued for one worker of a listener group | 4,096 |
| Packets a relay worker of a single-socket group hands over unsettled | 1,024 |
| Stateless resets from clients checked across a listener group's workers | 1,024 per second |

The stream and connection flow-control windows start at 256 KiB and 4 MiB and can grow to 1 MiB and 16 MiB
(`transport_options::initial_max_stream_data`, `initial_max_data`, `max_stream_data_window`, `max_data_window`).
Adjacent unread stream fragments share bounded chunks to limit allocation and queue overhead.
A listener queues up to 256 pending connections.

## See also

- [HTTP/3](../http3/README.md), which runs on this module
- [UDP](../net/udp.md) for `udp::endpoint`
- [DNS](../dns/README.md) to resolve names before connecting
- [Platform support](../platform-support.md) and [build options](../build-options.md)
- Tutorial: [QUIC and HTTP/3](../../tutorial/13-quic-and-http3.md)
- [Runnable example](../../../examples/tutorial_quic.cpp)
- [RFC 9000](https://www.rfc-editor.org/rfc/rfc9000)

## QUIC through CONNECT-UDP

An HTTP/3 URL client can send QUIC packets through a `proxy::chain` ending in a CONNECT-UDP hop.
QUIC uses injected packet I/O over IPv4 or IPv6. Set `chain::quic_transport` to tune the outer MASQUE connection.
Set `http3::limits::quic_transport` for the origin connection when making a URL call, or set
`http::pool_options::http3_transport` in the unified client.

Before the inner handshake, PACE checks the outbound path and the advertised DATAGRAM frame limits in both
directions, accounting for framing. An insufficient advertised limit fails with `message_size`. An outbound
path awaiting discovery can use the remaining proxy request budget. [CONNECT-UDP](../../guides/connect-udp.md)
