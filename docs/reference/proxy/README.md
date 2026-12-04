# SOCKS5 and outbound proxy chains

[简体中文](README.zh.md) · [Reference](../README.md) · [Client and server tutorial](../../tutorial/15-socks5.md)

Include `<pace/proxy.hpp>` with the package config `proxy = true`. This enables DNS. Add `tls = true` for HTTPS proxies
and `socks5_gssapi = true` for Kerberos. The named module is `pace.proxy`.

## Outbound connections

`proxy::address{host, port}` accepts IPv4, unbracketed IPv6 and ASCII hostnames. Construct a `proxy::chain` with
proxy URLs in connection order. `socks5://` resolves the next destination locally. `socks5h://` sends its hostname
to the proxy. PACE connects to the first proxy with Happy Eyeballs. Both SOCKS schemes default to port 1080.
`http://` and `https://` proxy URLs default to ports 80 and 443. Percent-encoded user information
supplies SOCKS credentials or HTTP Basic proxy authorization. Each HTTPS hop verifies its own proxy hostname.
`chain.trust` selects a borrowed TLS trust context for those hops. Origin TLS uses its own configuration.
CONNECT accepts HTTP/1.0 and HTTP/1.1 status lines that end immediately after the status code or include a
space and reason phrase. It validates the status line and all header fields within 16 KiB across informational
and final replies.
The tunnel returns all bytes after the final successful response head, including bytes received in the same read.

`co_await chain.connect(target)` returns a move-only `proxy::stream` satisfying `pace::byte_stream`.
`tcp::connect(host, port, {.proxy = chain})` returns the same type. The TLS overload accepts the destination,
expected certificate name and `{.proxy = chain}`. The nested `client` field carries the usual context, deadline,
cancellation, TLS trust and first-hop socket options. HTTP/1 client options, HTTP/2 and HTTP/3 URL limits accept
`.proxy = &chain`. WebSocket accepts `websocket::connect(peer, authority, {.proxy = chain})`. Its client timeout,
deadline and cancellation cover both the tunnel setup and the Upgrade.
HTTP/3 uses a SOCKS UDP association or a CONNECT-UDP tunnel.

An empty chain connects directly. Use `chain::from_environment(destination, secure)` or opt in through the
unified client to consult the environment. HTTPS uses HTTPS_PROXY and HTTP uses HTTP_PROXY. Both fall back to ALL_PROXY. NO_PROXY accepts a
comma-separated list of domain suffixes, IP literals, optional ports, CIDR networks and the wildcard `*`.
Numeric rules compare address bytes and match IPv4-mapped IPv6 against IPv4 rules. DNS suffix rules match on
label boundaries, ignore ASCII case and accept a trailing root dot. Lowercase variable names take precedence.
Keep the chain, its trust context and the reactor alive through use.

With HTTP/2 enabled, an HTTPS proxy hop offers `h2` and `http/1.1` by ALPN. A proxy that selects `h2` receives
a classic HTTP/2 CONNECT when establishing a tunnel. HTTP/1 URL requests to `http://` origins use absolute-form
forwarding at a final HTTPS proxy, with Basic proxy authorization when the proxy URL supplies credentials.
A final HTTPS proxy used this way offers HTTP/1.1. Earlier hops still establish the route to the final proxy.

The unified `http::client` also uses chains, including SOCKS UDP and CONNECT-UDP for HTTP/3.
Use `server_options::upstream_proxy_protocol` to emit a PROXY header on the SOCKS server's outbound CONNECT
stream. When the listener accepts trusted PROXY metadata, `access_request::source` is the reported client.
[Unified client](../http/clients.md) · [PROXY protocol](../net/tcp.md#proxy-protocol)

## Commands and authentication

`proxy::open(proxy_address, command, target, authentication, limits)` negotiates the chosen method and returns a
`connection` containing the stream and the first bound address. CONNECT makes the stream ready for data.
BIND first returns the listening address. Await `receive_reply(connection.transport)` for the accepted peer.
UDP ASSOCIATE uses the declared client UDP endpoint or a wildcard. Pass the connection to `udp_association::attach`,
or await `chain.associate()`. Use `send_to(bytes, target, mtu)` and `receive_from()` for complete datagrams.
The association owns its control connections and its local socket. Closing either end of a control connection
ends the association. The native QUIC injected packet policy can send via `send_to` and feed received datagrams
to `inject`. `local_endpoint()` supplies the bound UDP port.
To declare a concrete client endpoint, bind a socket on the control connection's context before calling `open`.
Pass its address and port to `open` and move the same socket into `udp_association::attach(connection, socket)`.
For a chain, `send_to` accounts for the SOCKS headers and protection at every hop before fragmenting at the final
hop. It uses at most 127 packets per send and reserves at most 1 MiB of wire bytes (packet count × MTU).
An MTU too small for the headers or a send above either limit throws `std::length_error`.

`authentication{method1, method2}` gives the first matching method server priority. Both peers default to
`no_auth`. A custom method declares a static one-byte `id` and a const
`authenticate(stream&, side, std::size_t maximum)` returning `task<std::string>` with the authenticated identity.
`password_method` sends RFC 1929 credentials on the client. The server awaits its `verify(const credentials&)`
callback. The username and password travel in cleartext on the SOCKS transport.
Use `chain.append(url, authentication{method1, method2})` to select a policy for an individual SOCKS hop.

`gss_method` uses a host-based name such as `socks@proxy.example`, default initiator credentials and the server's
acceptor credentials. Linux and BSD use the system GSS library, macOS uses GSS.framework, and Windows uses
Kerberos SSPI. Choose authentication only (the clear-data extension), integrity, confidentiality or selective
protection. The client requires the configured level. Selective mode calls `encrypt` with the bytes of each outgoing
record (`std::span<const std::byte>`) and encrypts by default. Protection applies to commands, replies, relayed bytes and UDP packets.
TCP checks records in order. UDP ASSOCIATE accepts authenticated gaps and reordered packets within a replay
window. POSIX clients request replay protection from the system GSS library. Windows clients use the SSPI
Kerberos context option `ISC_REQ_CONFIDENTIALITY_ONLY` for UDP associations. SSPI authenticates each packet, and
PACE checks its sequence number in the replay window. Protected UDP on Windows requires RFC 4121 wrap
tokens, as used with AES Kerberos tickets. When negotiating manually with
`authentication::negotiate`, pass `command::udp_associate` as the fourth argument for this mode.
Peers that request strict sequence detection for UDP can still lose reordered packets on providers that
reject out-of-order tokens before verifying them.

## Server policies

`serve(listener, options, authentication)` accepts and joins connections on the listener's reactor.

**With `no_auth` and no `authorize` callback, the listener must be bound to loopback.** A wildcard or non-loopback
listener in this configuration fails at startup. To serve other interfaces, supply an authorization policy, use
only authenticated methods, or deliberately set `allow_open_relay = true`.

`authorize` receives the TCP source, authenticated user, command and requested target. Return an
`access_decision` to deny the request, rewrite its target or select an outbound interface. After rewriting and
resolution, `authorize_endpoint` checks each numeric CONNECT or UDP destination and the accepted BIND peer.
If omitted, PACE calls `authorize` on these endpoints and uses only its `allow` result. Both checks see
IPv4-mapped IPv6 addresses in IPv4 form. `in_subnet` matches numeric addresses against CIDR.

UDP runs authorization at association setup and for each complete outbound datagram. The declared source address
and any nonzero port constrain packet admission. A wildcard address uses the TCP peer IP. An unspecified port is
learned only after a complete, authorized datagram is forwarded. BIND checks the accepted peer before the
second reply and closes the temporary listener when the control connection closes.

`bytes_per_second` shares a transfer budget across a user's connections and both directions. Unauthenticated
connections share one budget. TCP relays wait with at most one pending write per direction per connection,
so `max_connections` bounds the TCP backlog. The server drops new UDP datagrams when the user's queue has at
least 64 pending writes. Cancelled waits release their place in the queue. `before_write` may suspend for
application-specific throttling. `report` receives the request, completed transfer counters and error.
On Linux, unthrottled TCP relays use splice by default once buffered input has been delivered and both endpoints
are plain TCP. TLS or GSS-protected streams use copying. Set `relay.splice = false` to use copying for all streams.
`handoff` receives non-SOCKS TCP connections with the consumed first byte as an owned
`std::vector<std::byte>`. Pass the socket and those bytes to the four-argument HTTP/1 `serve_connection` overload. Negotiation starts before the first byte. The request phase
covers reading the command, setup (including any DNS lookup) and writing the reply. BIND uses its separate
accept timeout after the first reply. Frame limits apply to reads and writes.

| Default limit | Value |
|:--|:--|
| Greeting / authentication / request frame | 257 / 65,539 / 262 bytes |
| Negotiation / authentication / request timeout | 5 / 10 / 10 seconds |
| Total server handshake / BIND accept / UDP idle | 30 / 60 / 120 seconds |
| Active server connections | 256 |
| Reassembly payload / lifetime / fragment count | 65,535 bytes / 5 seconds / 127 |
| Distinct UDP destinations per address family and association | 1,024 |

### Shared HTTP and SOCKS5 port

Use `http::serve_gateway(listener, routes, gateway_options, socks_options, auth)` to serve SOCKS5 alongside
HTTP/1.1, HTTP/2 prior knowledge and HTTPS. It parses any required PROXY header before reading the first
application byte. SOCKS5 commands, access checks, authentication policies and trusted client metadata use
the same server as `proxy::serve()`. The SOCKS5 connection limit covers the whole shared listener. Pass the
SOCKS5 options and authentication policy directly to `serve_gateway()`; it owns the protocol handoff.
[Gateway reference](../gateway/README.md#shared-tcp-listener)

## Wire format and errors

The protocol functions take wire bytes as `std::span<const std::byte>` and return them as
`std::vector<std::byte>` (`encode_udp` returns one vector per fragment); credentials stay text. `frame_size` gives the next required prefix length
without consuming input. `decode_udp` borrows its input payload as a span. `reassembler::push` returns an owned datagram
when the sequence is complete. A gap, changed destination, expired deadline or size violation discards the queue.
The timeout may be increased. The minimum is five seconds.

`make_error_code(reply)` maps the nine replies in wire order to success, I/O error, permission denied, network
unreachable, host unreachable, connection refused, timeout, operation unsupported and address family unsupported.
`to_reply` maps equivalent system errors back and uses general failure for other errors. Coroutine operations
throw on failure and work with `pace::as_result`. Keep each stream and borrowed buffer alive and unmoved through
the operation. TCP permits one reader and one writer. A TLS tunnel serializes operations.


## CONNECT-UDP

`chain::associate(target)` uses CONNECT-UDP for a final HTTPS hop, or for a standalone
`masque://` hop (HTTP/3, default port 443). Earlier TCP hops can reach the final HTTPS proxy.
Set `chain::quic_trust` to a borrowed `tls::config` with ALPN `h3` to configure MASQUE trust.
`chain::quic_transport` holds the transport options for the outer MASQUE connection.
For SOCKS chains, `associate(target)` and `associate()` both open a UDP ASSOCIATE chain. A CONNECT-UDP
association preserves `send_to`, `receive_from`, and `close`, and `send_to` requires the original target.
`max_payload_size()` reports the tunnel's limit and oversize sends throw `std::length_error`.

When an HTTP/3 request finishes through a CONNECT-UDP tunnel, cancellation of the relay preserves the response
even if a pending capsule write resets the tunnel stream.

`connect_udp_template` expands and parses the configured path and query, including comma-separated simple
expressions such as `{target_host,target_port}`. Decimal ports can have leading zeros.

The server uses `connect_udp(options)` and shares its session limit across handler copies. It normalizes numeric
literals, including IPv4-mapped IPv6, before calling `authorize`. Candidate numeric endpoints must pass
`authorize_endpoint` or, when unset, the allow decision from `authorize`. The endpoint check uses only the allow decision. Idle expiry or a terminal UDP error ends the session and releases its HTTP stream.
A missing or truncated Context ID is a protocol error. Unrecognized nonzero Context IDs are ignored. It returns 400 for malformed
targets, 403 for policy rejection, 407 for failed authentication, 502 for unavailable destinations or
DNS failures, and 503 when the session limit is reached. Authorization denies by default.
`udp_dns_transport(chain)` supplies a UDP upstream for a DNS resolver with explicitly configured servers.
See [CONNECT-UDP](../../guides/connect-udp.md).
