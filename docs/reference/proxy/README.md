# SOCKS5 and outbound proxy chains

[简体中文](README.zh.md) · [Reference](../README.md) · [Client and server tutorial](../../tutorial/15-socks5.md)

Include `<pace/proxy.hpp>` with the package config `proxy = true`. This enables DNS. Add `tls = true` for HTTPS proxies
and `socks5_gssapi = true` for Kerberos. The named module is `pace.proxy`.

## Outbound connections

`proxy::address{host, port}` accepts IPv4, unbracketed IPv6 and ASCII hostnames. Construct a `proxy::chain` with
proxy URLs in connection order. `socks5://` resolves the next destination locally. `socks5h://` sends its hostname
to the proxy. PACE connects to the first proxy with Happy Eyeballs. Both SOCKS schemes default to port 1080.
`http://` and `https://` use HTTP/1.1 CONNECT, with default ports 80 and 443. Percent-encoded user information
supplies SOCKS credentials or HTTP Basic proxy authorization. Each HTTPS hop verifies its own proxy hostname.
`chain.trust` selects a borrowed TLS trust context for those hops. Origin TLS uses its own configuration.

`co_await chain.connect(target)` returns a move-only `proxy::stream` satisfying `pace::byte_stream`.
`tcp::connect(host, port, {.proxy = chain})` returns the same type. The TLS overload accepts the destination,
expected certificate name and `{.proxy = chain}`. The nested `client` field carries the usual context, deadline,
cancellation, TLS trust and first-hop socket options. HTTP/1 client options, HTTP/2 and HTTP/3 URL limits accept
`.proxy = &chain`. WebSocket accepts `websocket::connect(peer, authority, {.proxy = chain})`.
HTTP/3 uses a SOCKS UDP association. Every hop on that route must support UDP ASSOCIATE.

An empty chain connects directly. Only `chain::from_environment(destination, secure)` consults the environment.
HTTPS destinations try HTTPS_PROXY, then ALL_PROXY. Other destinations use ALL_PROXY. NO_PROXY accepts a
comma-separated list of domain suffixes, IP literals, optional ports, CIDR networks and the wildcard `*`.
Lowercase variable names take precedence. Keep the chain, its trust context and the reactor alive through use.

## Commands and authentication

`proxy::open(proxy_address, command, target, authentication, limits)` negotiates the chosen method and returns a
`connection` containing the stream and the first bound address. CONNECT makes the stream ready for data.
BIND first returns the listening address. Await `receive_reply(connection.transport)` for the accepted peer.
UDP ASSOCIATE uses the declared client UDP endpoint or a wildcard. Pass the connection to `udp_association::attach`,
or await `chain.associate()`. Use `send_to(bytes, target, mtu)` and `receive_from()` for complete datagrams.
The association owns its control connections and its local socket. Closing either end of a control connection
ends the association. The native QUIC injected packet policy can send via `send_to` and feed received datagrams
to `inject`. `local_endpoint()` supplies the bound UDP port.

`authentication{method1, method2}` gives the first matching method server priority. Both peers default to
`no_auth`. A custom method declares a static one-byte `id` and a const
`authenticate(stream&, side, std::size_t maximum)` returning `task<std::string>` with the authenticated identity.
`password_method` sends RFC 1929 credentials on the client. The server awaits its `verify(const credentials&)`
callback. The username and password travel in cleartext on the SOCKS transport.
Use `chain.append(url, authentication{method1, method2})` to select a policy for an individual SOCKS hop.

`gss_method` uses a host-based name such as `socks@proxy.example`, default initiator credentials and the server's
acceptor credentials. Linux and BSD use the system GSS library, macOS uses GSS.framework, and Windows uses
Kerberos SSPI. Choose authentication only (the clear-data extension), integrity, confidentiality or selective
protection. The client requires the configured level. Selective mode calls `encrypt` for each outgoing record
and encrypts by default. Protection applies to commands, replies, relayed bytes and UDP packets.

## Server policies

`serve(listener, options, authentication)` accepts and joins connections on the listener's reactor.
`authorize` receives the TCP source, authenticated user, command and destination. Return an `access_decision` to
deny, rewrite the destination or select an outbound interface. `in_subnet` matches numeric addresses against CIDR.
For UDP, authorization runs on association setup and again for each complete outbound datagram. A wildcard source
uses the TCP peer IP and learns its UDP port from the first valid packet. BIND checks the requested address and
any nonzero port before the second success reply.

`bytes_per_second` shares a transfer budget across a user's connections and both directions. `before_write` may
suspend for application-specific throttling. `report` receives the request, completed transfer counters and error.
`handoff` receives non-SOCKS TCP connections with the consumed first byte. Pass the socket and prefix to the
four-argument HTTP/1 `serve_connection` overload.

| Default limit | Value |
|:--|:--|
| Greeting / authentication / request frame | 257 / 65,539 / 262 bytes |
| Negotiation / authentication / request timeout | 5 / 10 / 10 seconds |
| Total server handshake / BIND accept / UDP idle | 30 / 60 / 120 seconds |
| Active server connections | 256 |
| Reassembly payload / lifetime / fragment count | 65,535 bytes / 5 seconds / 127 |
| Distinct UDP destinations per address family and association | 1,024 |

## Wire format and errors

The protocol functions take and return wire bytes in strings. `frame_size` gives the next required prefix length
without consuming input. `decode_udp` borrows its input payload. `reassembler::push` returns an owned datagram
when the sequence is complete. A gap, changed destination, expired deadline or size violation discards the queue.
The timeout may be increased. The minimum is five seconds.

`make_error_code(reply)` maps the nine replies in wire order to success, I/O error, permission denied, network
unreachable, host unreachable, connection refused, timeout, operation unsupported and address family unsupported.
`to_reply` maps equivalent system errors back and uses general failure for other errors. Coroutine operations
throw on failure and work with `pace::as_result`. Keep each stream and borrowed buffer alive and unmoved through
the operation. TCP permits one reader and one writer. A TLS tunnel serializes operations.
