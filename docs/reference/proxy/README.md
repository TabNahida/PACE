# SOCKS5 and outbound proxy chains

[简体中文](README.zh.md) · [Reference](../README.md) · [Client and server tutorial](../../tutorial/15-socks5.md)

Include `<pace/proxy.hpp>` with the package config `proxy = true`. This enables DNS. Add `tls = true` for HTTPS proxies
and `socks5_gssapi = true` for Kerberos. The named module is `pace.proxy`.

| Header | Contents |
|:--|:--|
| `<pace/proxy.hpp>` | Everything below |
| `<pace/proxy/chain.hpp>` | `chain`, `connect_options`, the proxied `tcp::connect` and `tls::connect` overloads |
| `<pace/proxy/client.hpp>` | `connection`, `open`, `http_connect`, `udp_association`, `udp_path` ([over a caller's transport](#over-a-callers-transport)) |
| `<pace/proxy/stream.hpp>` | `stream` |
| `<pace/proxy/server.hpp>` | `serve`, `server_options`, `access_request`, `access_phase`, `access_decision`, `server_authenticator`; the [inbound pieces](#socks5-inbounds) `accept_request`, `server_request`, `send_reply`, `server_udp_association`, `udp_relay_options`, `client_datagram` |
| `<pace/proxy/auth.hpp>` | `no_auth`, `password_method`, `authentication_policy`, `handshake_options` |
| `<pace/proxy/gss.hpp>` | `gss_method`, `gss_protection`, with `socks5_gssapi = true` |
| `<pace/proxy/policy_callback.hpp>` | `policy_callback` |
| `<pace/proxy/protocol.hpp>` | `address`, `command`, `reply`, `credentials` (an RFC 1929 username and password), `datagram` (a complete UDP payload and its address), `in_subnet` and the [wire codec](#wire-format-and-errors) |
| `<pace/proxy/connect_udp.hpp>` | [CONNECT-UDP](#connect-udp): `connect_udp`, `connect_udp_options`, `connect_udp_template`, `udp_dns_transport` |
| `<pace/proxy/connect_ip.hpp>`, `<pace/proxy/ip.hpp>` | [CONNECT-IP](connect-ip.md): `connect_ip`, `connect_ip_options`, `ip_tunnel` and the address types; the client is `chain::connect_ip` |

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

`co_await chain.connect(target, client_options)` returns a move-only `proxy::stream` satisfying `pace::byte_stream`.
`client_options::transport` applies to the first hop's socket, and `client_options::context`, when set, must be the
running context. `tcp::connect(host, port, {.proxy = chain})` returns the same type. The TLS overload accepts the
destination, expected certificate name and `{.proxy = chain}`, and verifies the origin with `client.tls`.
`proxy::connect_options` holds the chain as `std::reference_wrapper<const chain>`: it binds only a named chain, so
`{.proxy = proxy::chain{urls}}` does not compile, and it has no default, so `tcp::connect(endpoint, {})` still
selects the direct overload. The chain must outlive the operation. The nested `client` field carries the usual
context, TLS trust and first-hop socket options; deadlines and cancellation come from the enclosing operation.
`http1::client_options`, `http2::client_options` and `http3::client_options` accept `.proxy = &chain`. WebSocket accepts
`websocket::connect(peer, authority, {.proxy = chain})`; the enclosing deadline covers both the tunnel setup and
the Upgrade.

`proxy::stream` reports `remote_endpoint()` (the first hop: the proxy for a tunnel, the client for an accepted
connection), `local_endpoint()`, `selected_protocol()` (the ALPN of its outermost TLS layer) and
`supports_concurrent_io()` (true for a plain TCP tunnel). `start_tls(peer, trust)` runs a verified TLS client
handshake inside the tunnel; a null `trust` uses system trust. `close_gracefully(linger)` half-closes and drains
like `tcp::stream`. The public constructor `stream(tcp::stream, pre_read)` wraps a connected or accepted socket and
replays `pre_read` first; `stream(any_stream, pre_read)` wraps any other transport
([over a caller's transport](#over-a-callers-transport)). A moved-from stream may only be destroyed, assigned to, or asked `is_open()`, `close()`
and `context()`.
HTTP/3 uses a SOCKS UDP association or a CONNECT-UDP tunnel.

An empty chain connects directly. Use `chain::from_environment(destination, scheme)` (`scheme` defaults to `"http"`;
pass `"https"` for TLS origins) or opt in through the unified client to consult the environment. A scheme reads
`<scheme>_proxy`, then `<SCHEME>_PROXY`, and both fall back to `all_proxy`/`ALL_PROXY`. Uppercase `HTTP_PROXY` is
ignored while `REQUEST_METHOD` is set: under CGI it carries the request's `Proxy` header (httpoxy, CVE-2016-5385),
as curl and Go also assume. On Windows, where environment names ignore case, lowercase `http_proxy` is ignored
too. An invalid scheme throws `std::invalid_argument`. NO_PROXY accepts a
comma-separated list of domain suffixes, IP literals, optional ports, CIDR networks and the wildcard `*`.
Numeric rules compare address bytes and match IPv4-mapped IPv6 against IPv4 rules. DNS suffix rules match on
label boundaries, ignore ASCII case and accept a trailing root dot. Lowercase variable names take precedence.
Keep the chain, its trust context and the reactor alive through use.

`chain(urls)` and `append(url)` throw `std::invalid_argument` for a missing or unsupported scheme, a path, query
or fragment, user information without a password, or credentials longer than 255 bytes. `append(url, policy)`
takes any authentication policy for a SOCKS hop and throws `std::invalid_argument` for a non-SOCKS URL or one with
user information. `chain::handshake` holds the `handshake_options` of every SOCKS hop and bounds HTTP CONNECT
exchanges with its `request_timeout`.

With HTTP/2 enabled, an HTTPS proxy hop offers `h2` and `http/1.1` by ALPN. A proxy that selects `h2` receives
a classic HTTP/2 CONNECT when establishing a tunnel. HTTP/1 URL requests to `http://` origins use absolute-form
forwarding at a final HTTPS proxy, with Basic proxy authorization when the proxy URL supplies credentials.
A final HTTPS proxy used this way offers HTTP/1.1. Earlier hops still establish the route to the final proxy.

The unified `http::client` also uses chains, including SOCKS UDP and CONNECT-UDP for HTTP/3.
Use `server_options::upstream_proxy_protocol` to emit a PROXY header on the SOCKS server's outbound CONNECT
stream. When the listener accepts trusted PROXY metadata, `access_request::source` is the reported client.
[Unified client](../http/clients.md) · [PROXY protocol](../net/tcp.md#proxy-protocol)

## Commands and authentication

`proxy::open(proxy_address, command, target, authentication, handshake_options)` negotiates the chosen method and returns a
`connection` containing the stream and the first bound address. CONNECT makes the stream ready for data.
BIND first returns the listening address. Await `receive_reply(connection.transport)` for the accepted peer.
UDP ASSOCIATE uses the declared client UDP endpoint or a wildcard. Pass the connection to `udp_association::attach`,
or await `chain.associate()`. Use `send_to(bytes, target, mtu)` and `receive_from()` for complete datagrams.
The association owns its control connections and its local socket. Closing either end of a control connection
ends the association. QUIC's injected packet policy can send via `send_to` and feed received datagrams
to `inject`. `local_endpoint()` supplies the bound UDP port.
To declare a concrete client endpoint, bind a socket on the control connection's context before calling `open`.
Pass its address and port to `open` and move the same socket into `udp_association::attach(connection, socket)`.
For a chain, `send_to` accounts for the SOCKS headers and protection at every hop before fragmenting at the final
hop. It uses at most 127 packets per send and reserves at most 1 MiB of wire bytes (packet count × MTU).
An MTU above 65,535 or too small for the headers throws `std::invalid_argument`; a send above either limit throws
`std::system_error` with `std::errc::message_size`. `uses_quic_datagrams()` tells whether a CONNECT-UDP
association sends HTTP/3 datagrams as QUIC DATAGRAM frames. A moved-from association may only be destroyed,
assigned to or closed.

`authentication{method1, method2}` gives the first matching method server priority. Both peers default to
`no_auth`. A custom method satisfies the `authentication_method` concept: a static one-byte `id` (0–254, distinct
within a policy) and a const `authenticate(stream&, role, std::size_t maximum)` returning `task<std::string>` with
the authenticated identity; `role::client` or `role::server` says which end runs. A method whose subnegotiation
depends on the command (as `gss_method` does for UDP) also offers `authenticate(stream&, role, std::size_t,
command)` and satisfies `command_aware_method`; `negotiate` then passes the command.
A whole policy satisfies `authentication_policy`: a const `negotiate(stream&, role, handshake_options, command)`
returning the identity and a constant `requires_authentication`. `authentication<Methods...>` sets it to true when
no method is `no_auth` (id 0), so a custom method with a nonzero id counts as authenticating its peer. `serve`,
`serve_gateway`, `open` and `chain::append` check their policy, and `authentication` its methods, with
`static_assert`s that name the missing member ([minimal implementations](../customization-points.md#socks5-authentication)).
`password_method` sends RFC 1929 `login` credentials on the client. The server accepts the peers for which
`verify(const password_request&)` answers true; the request holds the `login` and the client's `source` endpoint.
An empty `verify` rejects everyone, and `verify` may be a plain function or a coroutine returning `task<bool>`.
The username and password travel in cleartext on the SOCKS transport.
Use `chain.append(url, authentication{method1, method2})` to select a policy for an individual SOCKS hop.

`gss_method` uses a host-based name such as `socks@proxy.example`, default initiator credentials and the server's
acceptor credentials. Linux and BSD use the system GSS library, macOS uses GSS.framework, and Windows uses
Kerberos SSPI. Choose authentication only (the clear-data extension), integrity, confidentiality or selective
protection with `gss_protection`. The client requires the configured level. Selective mode calls `encrypt` with the bytes of each outgoing
record (`std::span<const std::byte>`) and encrypts by default. Protection applies to commands, replies, relayed bytes and UDP packets.
TCP checks records in order. UDP ASSOCIATE accepts authenticated gaps and reordered packets within a replay
window. POSIX clients request replay protection from the system GSS library. Windows clients use the SSPI
Kerberos context option `ISC_REQ_CONFIDENTIALITY_ONLY` for UDP associations. SSPI authenticates each packet, and
PACE checks its sequence number in the replay window. Protected UDP on Windows requires RFC 4121 wrap
tokens, as used with AES Kerberos tickets. When negotiating manually with
`authentication::negotiate`, pass `command::udp_associate` as the fourth argument for this mode.
Peers that request strict sequence detection for UDP can still lose reordered packets on providers that
reject out-of-order tokens before verifying them.

## Over a caller's transport

`open()`, `chain` and `udp_association::attach(connection)` dial their own sockets. When the way to the proxy is a
transport the application already holds (another proxy's tunnel, a TLS stream, a stream from a userspace TCP stack,
or, for datagrams, another association or a socket bound to an egress interface), the same handshakes run over it:

```cpp
// <pace/proxy/client.hpp>
namespace pace::proxy
{
template <class Auth = authentication<no_auth>>
task<connection> open(any_stream transport, command cmd, address target, Auth auth = Auth(no_auth{}),
                      handshake_options options = {});
task<stream> http_connect(any_stream transport, address target, std::optional<credentials> login = {},
                          handshake_options options = {});
task<stream> http_connect(any_stream transport, address target, std::optional<credentials> login,
                          handshake_options options, http::header_map fields);

struct udp_relay_route
{
    address relay;
    std::vector<address> trusted_senders{};
    bool path_verifies_name = false;
};

class udp_association
{
public:
    static task<udp_association> attach(connection control, any_datagram_transport<address> path);
    static task<udp_association> attach(connection control, any_datagram_transport<address> path, udp_relay_route route);
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    [[nodiscard]] io_context& context() const noexcept;
    // ... and the members above
};

class udp_path
{
public:
    explicit udp_path(udp::socket socket);
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    [[nodiscard]] udp::endpoint local_endpoint() const;
    [[nodiscard]] udp::socket& socket() noexcept;
};
}

// <pace/proxy/stream.hpp>
class stream
{
public:
    // A constrained template: only an any_stream argument selects it.
    explicit stream(any_stream transport, std::span<const std::byte> pre_read = {});
};
```

**SOCKS5.** `open(transport, cmd, target, auth, options)` takes the connection to a SOCKS5 server as an
[`any_stream`](../net/transports.md#any_stream), so any stream moved into it works: a `tcp::stream`, the
`proxy::stream` of another tunnel (SOCKS over SOCKS), a `tls::stream`. It runs exactly the handshake of
`open(proxy, ...)`, the same code: the policy's method negotiation and authentication (`no_auth`, `password_method`,
`gss_method` or a custom policy) within `negotiation_timeout` and `authentication_timeout`, then the command within
`request_timeout`, with the frame limits of `options`. A failure reply throws `std::system_error` with the reply's
code (`reply::connection_refused` compares equal to it, for example), a rejected password `reply::denied`. The
returned `connection` owns the transport inside a `proxy::stream`; for CONNECT it carries data, for BIND await
`receive_reply`, for UDP ASSOCIATE pass it to `udp_association::attach`. Any failure destroys, and so closes, the
transport. `password_method` credentials travel in cleartext unless the caller's transport is encrypted (TLS, or a
tunnel that is).

**HTTP CONNECT.** `http_connect(transport, target, login, options)` sends the HTTP/1.1 CONNECT a chain's `http://`
hop sends, with `Proxy-Authorization: Basic` when `login` is set, and returns the tunnel. It is the same exchange as
the chain's: HTTP/1.0 and HTTP/1.1 status lines, informational responses skipped, every head validated within
16 KiB, and the bytes the proxy sent after the final response head replayed before anything else is read. TLS to
an HTTPS proxy is the caller's: pass the `tls::stream`; over a plain transport the Basic credentials are cleartext.
When its ALPN selected `h2`, an HTTP/2 CONNECT is sent instead (with the `http2` module; without it, or over a
transport whose `supports_concurrent_io()` is false, since HTTP/2 reads while it writes,
`std::errc::operation_not_supported`). `options.request_timeout` bounds the exchange (`std::errc::timed_out`). A final
status other than 2xx, 407 included, throws `std::system_error(reply::denied)` whose message is `proxy returned
<status>`, over HTTP/1.1 and HTTP/2 alike; a malformed head throws `std::system_error(std::errc::protocol_error)`, an
oversized one `message_size`.

Pass an `http::header_map` as the fifth argument for application fields on this hop. Both versions validate names and values before writing. Pseudo-fields, Host, Proxy-Authorization, connection and framing fields, TE, Trailer and Expect are reserved. Invalid fields throw `std::invalid_argument`. HTTP/2 preserves `never_index` and the normal HPACK sensitive-field policy. Catch `connect_refused`, derived from `std::system_error`, and use `status()` for the final refusal status. Its `code()` remains `reply::denied`. Timeouts and protocol errors retain their own codes.

```cpp
pace::http::header_map fields{{"X-Test", "yes", true}};
auto tunnel = co_await pace::proxy::http_connect(std::move(transport), target, login, {}, std::move(fields));
```

**`proxy::stream` over any transport.** `stream(any_stream, pre_read)` is what both functions build; construct one
yourself to run a policy's `negotiate()` or `receive_reply` by hand. It takes only an `any_stream`
(move a stream into one first), so that `proxy::stream` stays a `byte_stream` an `any_stream` can hold.
`remote_endpoint()` and `local_endpoint()` are those of a wrapped `tcp::stream` and empty for any other transport,
since the far end of a tunnel is not a socket peer. `supports_concurrent_io()` is the wrapped stream's, so an HTTP/1
client over a tunnel on a sequential transport sends a request body before reading the response, and a TLS layer
started with `start_tls` keeps the same answer. Reads, writes, `close_gracefully`, `selected_protocol()` and
Linux splicing go to the wrapped stream, and `start_tls` or a `tls::stream` over it keeps the interruptible reads of
a wrapped TCP or proxy stream: a TLS read cancelled while it waits for input leaves the tunnel usable.

**UDP over a caller's datagram path.** `udp_association::attach(control, path)` takes the UDP ASSOCIATE
`connection` (from either `open`) and a [`any_datagram_transport<address>`](../net/transports.md#any_datagram_transport),
any type with `send_to(bytes, address)`, `receive_from(buffer)`, `close()` and `context()` on the control's context
(else `std::invalid_argument`). `attach` resolves nothing: a lookup here would leave this host outside the route the
path takes and fail for names only the far end knows. So when the relay's BND.ADDR is a host name and the path is
not a `udp_path`, `attach` throws `std::invalid_argument`; resolve the name under the application's own policy (for
example through the same outbound) and set `control.bound.host` to its address. The address matters because replies
arrive under it: an outer association reports the numeric source its server wrote. A `udp_path` sends from this host
anyway, so it is given the name and resolves it itself. A wildcard BND.ADDR (`0.0.0.0`, `::`, empty), which servers send to mean their own address, is
replaced by the control stream's remote address when it is a TCP connection to the server; over a tunnel that
address is unknown and `attach` throws `std::invalid_argument`, so set `control.bound.host` to the server's address
first. Everything else is the association above: `send_to` fragments at its `mtu` (a path that adds headers of its
own, such as another association, needs an `mtu` that leaves room for them), `receive_from` reassembles fragments,
packets whose sender is not the relay (compared as addresses, numerically for IP literals) are dropped, and closing
either end of the control connection ends the association. The association owns the path and closes it with
itself. `local_endpoint()` is that of a `udp_path` or of an inner association, and empty for other paths.

Use `attach(control, path, route)` for a named relay on a custom path. Supply the exact BND.ADDR name and port. For a wildcard, supply the configured proxy name and retain the port. Datagrams go to this logical address. Supply complete trusted numeric reply endpoints, or set `path_verifies_name = true` only when the bound path authenticates the peer itself and reports its logical name and port. Choose exactly one mode. Filtering precedes decoding and reassembly. This overload rejects local `udp_path` and never performs local DNS or direct fallback.

```cpp
pace::proxy::udp_relay_route route{{"relay.example", 5300}, {{"192.0.2.42", 5300}}};
auto association = co_await pace::proxy::udp_association::attach(
    std::move(control), std::move(path), std::move(route));
```

`udp_path` is the path over a `udp::socket`, for example one bound to an egress interface. `send_to` sends to a
numeric address directly and resolves a host name on its first use with `dns::async_resolve` and the system's
resolver configuration, whose queries do not leave through the socket's interface, preferring an address of the socket's current
family and otherwise taking the first (a dual-stack IPv6 socket reaches an IPv4 address, an unbound socket of
automatic family switches to IPv6), keeping the last 16 names it resolved; `receive_from` reports a
datagram from such a resolved endpoint as coming from the name, so the association's sender check matches a relay
named by a host name, and other datagrams with their numeric address. `socket()` reaches the socket for options.

**Nested associations.** `receive_from(buffer)` and `context()` make `udp_association` a
`datagram_transport<udp_association, address>`: `receive_from` copies the payload into `buffer`, reports its source
as the sender and sets `truncated` when it did not fit. An association can therefore carry another one, UDP through
a SOCKS chain built from the pieces:

<!-- snippet: nested-udp-association -->
```cpp
// An association with the outer proxy.
auto outer_control = co_await open(outer_proxy, command::udp_associate, {});
auto outer_udp = co_await udp_association::attach(std::move(outer_control));
// The inner proxy's control connection runs through a CONNECT tunnel of the outer proxy...
auto hop = co_await open(outer_proxy, command::connect, inner_proxy);
auto inner_control = co_await open(std::move(hop.transport), command::udp_associate, {});
// ...and its datagrams through the outer association, which the nested one now owns.
auto nested = co_await udp_association::attach(std::move(inner_control), std::move(outer_udp));
```

Closing the nested association closes the outer one, and the outer control connection with it. The inner association
does not know the outer one's headers: its `max_payload_size()` stays 65,507, so pass `send_to` an `mtu` that leaves
room for the outer SOCKS header (10 bytes for an IPv4 relay, 22 for IPv6) and for the outer path. Otherwise the outer
association fragments large datagrams (it refuses only what needs more than 127 fragments), and many SOCKS servers
drop fragments.
`chain::associate()` builds the same route in one call, accounting for every hop's headers in its MTU.

**`attach(connection)` and `attach(connection, socket)` send outside the control stream.** They bind or take a local
UDP socket and send straight to the relay, even when the control connection itself runs through a tunnel (opened with
`open(any_stream, ...)`); only `attach(connection, path)` routes the datagrams. A wildcard BND.ADDR on a control
stream whose remote endpoint is unknown throws `std::invalid_argument` there too.

## Server policies

`serve(listener, options, authentication)` accepts and joins connections on the listener's reactor. Invalid
options (no allowed command, a zero connection limit, a non-positive timeout or rate, frame bounds below the
protocol minimum) throw `std::invalid_argument` when serving starts.

**The server serves CONNECT only by default.** BIND opens listening sockets on the server and UDP ASSOCIATE a UDP
relay, so enable them in `allowed_commands`, for example
`{.allowed_commands = {proxy::command::connect, proxy::command::udp_associate}}`. Other commands are answered with
`reply::command_unsupported` before `authorize` runs.

**With `no_auth` and no `authorize` callback, the listener must be bound to loopback.** The check is derived from the
policy type's `requires_authentication`, not from a flag the caller sets. A wildcard or non-loopback listener in
this configuration fails at startup. To serve other interfaces, supply an authorization policy, use only
authenticated methods, or deliberately set `allow_open_relay = true`. When the server starts, an empty `authorize`
therefore allows every request that reaches it.

`authorize` receives the TCP source, authenticated user, command and requested target. Return an
`access_decision` to grant the request (`allow = true`), rewrite its target or select an outbound interface; a
default-constructed decision denies. After rewriting and
resolution, `authorize_endpoint` checks each numeric CONNECT or UDP destination and the accepted BIND peer.
If omitted, PACE calls `authorize` on these endpoints and uses only its `allow` result. Both checks see
IPv4-mapped IPv6 addresses in IPv4 form. Both callbacks, like CONNECT-UDP's, are `policy_callback`s: assign a
plain function or a coroutine returning `task<access_decision>` or `task<bool>`, so a policy can consult a database
without blocking the reactor. `in_subnet(host, cidr)` matches numeric addresses against CIDR, answers false for a
hostname and throws `std::invalid_argument` for a malformed block. PACE does not filter loopback, link-local or
metadata destinations itself; do that in `authorize_endpoint`.

UDP runs authorization at association setup and for each complete outbound datagram, and
`access_request::phase` tells the two apart. At setup it is `access_phase::request` and `target` is the source
endpoint the client declared, usually `0.0.0.0:0`, not a destination. For a datagram it is `access_phase::datagram`
and `target` is the datagram's destination; the endpoint checks that follow carry the same phase. A destination
allow-list therefore applies to the datagram phase and lets the setup pass:

```cpp
options.authorize = [](const pace::proxy::access_request& req)
{
    const bool setup = req.cmd == pace::proxy::command::udp_associate
                       && req.phase == pace::proxy::access_phase::request;
    return pace::proxy::access_decision{.allow = setup || pace::proxy::in_subnet(req.target.host, "192.0.2.0/24")};
};
```

CONNECT and BIND are decided once, with `access_phase::request`. The declared source address
and any nonzero port constrain packet admission. A wildcard address uses the TCP peer IP. An unspecified port is
learned only after a complete, authorized datagram is forwarded. BIND checks each accepted peer before the
second reply: a connection from another address or port, or one the endpoint check refuses, is closed and the
server keeps waiting for the expected peer until `bind_timeout`. It closes the temporary listener when the
control connection closes.

`bytes_per_second` (an optional rate; empty is unlimited) shares a transfer budget across a user's connections and
both directions. Unauthenticated connections share one budget. TCP relays wait with at most one pending write per direction per connection,
so `max_connections` bounds the TCP backlog. The server drops new UDP datagrams when the user's queue has at
least 64 pending writes. Cancelled waits release their place in the queue. `before_write` receives the `access_request`, the direction
(`a_to_b` is client to target) and the size, and may suspend for application-specific throttling. `report`
receives the request, completed transfer counters and error. An established TCP relay ends after 5 minutes without
traffic in either direction (`relay.idle_timeout`; an empty optional disables it).
On Linux, unthrottled TCP relays use splice by default once buffered input has been delivered and both endpoints
are plain TCP. TLS or GSS-protected streams use copying. Set `relay.splice = false` to use copying for all streams.
`handoff` receives non-SOCKS TCP connections with the consumed first byte as an owned
`std::vector<std::byte>`. Pass the socket and those bytes to the four-argument HTTP/1 `serve_connection` overload, or to
[`http1::serve_proxy`](../http1/forward-proxy.md) for a mixed SOCKS and HTTP proxy port. Negotiation starts before the first byte. The request phase
covers reading the command, setup (including any DNS lookup) and writing the reply. BIND uses its separate
accept timeout after the first reply. Frame limits apply to reads and writes.

| Default limit | Value |
|:--|:--|
| Greeting / authentication / request frame | 257 / 65,539 / 262 bytes |
| Negotiation / authentication / request timeout | 5 / 10 / 10 seconds |
| Total server handshake / BIND accept / UDP idle / TCP relay idle | 30 / 60 / 120 / 300 seconds |
| Active server connections | 256 |
| Reassembly payload / lifetime / fragment count | 65,535 bytes / 5 seconds / 127 |
| Distinct UDP destinations per address family and association | 1,024 |

### Shared HTTP and SOCKS5 port

Use `gateway::serve_gateway(listener, routes, gateway_options, socks_options, auth)`, with `auth` an
`authentication_policy`, to serve SOCKS5 alongside
HTTP/1.1, HTTP/2 prior knowledge and HTTPS. It parses any required PROXY header before reading the first
application byte. SOCKS5 commands, access checks, authentication policies and trusted client metadata use
the same server as `proxy::serve()`. The SOCKS5 connection limit covers the whole shared listener. Pass the
SOCKS5 options and authentication policy directly to `serve_gateway()`; it owns the protocol handoff.
[Gateway reference](../gateway/README.md#shared-tcp-listener)

## Optional SOCKS4/4a inbound

After a mixed listener recognizes version 4, call `accept_socks4(client, pre_read, options)` explicitly. It accepts TCP or `any_stream`, supports CONNECT only and preserves payload read ahead. The returned `socks4_request` owns the control stream, target and unverified `userid`. The application routes names. Defaults limit each field to 255 bytes and the handshake to ten seconds. Set `socks4_options::require_authentication` to send 91 and throw a denial when authentication is mandatory. SOCKS5 listeners never downgrade automatically. After authorization, `send_socks4_reply` sends 90 for a grant or 91 for a rejection. The optional third argument is a bound IPv4 address and port.

```cpp
auto request = co_await pace::proxy::accept_socks4(std::move(client), pre_read, options);
bool grant = co_await authorize_and_connect(request.target);
co_await pace::proxy::send_socks4_reply(request.control, grant);
```

## SOCKS5 inbounds

`serve()` is a whole server: after authorization it connects, binds or opens UDP sockets and relays by itself. An
inbound whose sessions go to the application's own router (direct, another proxy, a tunnel, a block rule) needs only
the handshake, and then the pieces:

```cpp
// <pace/proxy/server.hpp>
namespace pace::proxy
{
struct server_request
{
    stream control;          // the client connection; after a success reply to CONNECT, the tunnel's data
    command cmd;
    address target;          // as the client sent it: host name or IP literal, and port
    std::string user;        // the authenticated identity, or empty
    tcp::endpoint source;    // the socket peer, or the client of a trusted PROXY header
};

template <class Auth = authentication<no_auth>>
task<server_request> accept_request(tcp::stream client, std::span<const std::byte> pre_read = {},
                                    Auth auth = Auth(no_auth{}), handshake_options options = {});
template <class Auth = authentication<no_auth>>
task<server_request> accept_request(any_stream client, std::span<const std::byte> pre_read = {},
                                    Auth auth = Auth(no_auth{}), handshake_options options = {});
task<void> send_reply(stream& control, reply status, address bound = {});

struct udp_relay_options
{
    std::optional<udp::endpoint> local{};             // empty: the control connection's local address, port 0
    bool reassemble = true;                           // false drops every fragment
    std::chrono::milliseconds setup_timeout{10000};   // a declared host name's lookup and the reply
};

struct client_datagram
{
    address target;          // the destination the client named, as sent
    std::vector<std::byte> data;
    udp::endpoint source;    // the client endpoint it came from
};

class server_udp_association
{
public:
    static task<server_udp_association> open(server_request& request, udp_relay_options options = {});
    task<client_datagram> receive();
    bool accept_client(const udp::endpoint& source);
    [[nodiscard]] std::optional<udp::endpoint> client_endpoint() const;
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    [[nodiscard]] udp::endpoint local_endpoint() const;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    void close() noexcept;
};
}
```

**The handshake.** `accept_request(client, pre_read, auth, options)` is the server side of `open()`: it negotiates
the policy's method and authenticates within `negotiation_timeout` and `authentication_timeout`, then reads the command
within `request_timeout`, each frame within its bound, and returns the request. Nothing is connected or bound. A
client that offers no acceptable method gets 0xFF and a rejected password status 1; both throw
`std::system_error(reply::denied)`. After authentication a malformed request, an unknown command, an unknown address
type or a timeout is answered with its reply code (`failure`, `command_unsupported`, `address_unsupported`,
`ttl_expired`) and thrown with it; a cancellation is not answered. `target` is the destination exactly as sent, a
host name stays a host name, and `cmd` is any of the three commands: an inbound that serves only some answers the
others with `send_reply(control, reply::command_unsupported)`. `source` is the socket peer with IPv4-mapped IPv6 in
IPv4 form, or the client a trusted PROXY header reports: the header is read first when the listener expects one.
`pre_read` is replayed before the stream's own input, so a shared port that peeked the version byte to tell SOCKS5
from HTTP hands the connection over with it; it is copied when the handshake starts. The `any_stream` overload runs
the same handshake over a transport an inbound holds (a tunnel, a TLS stream); there `source` is empty unless the
stream holds a `tcp::stream`. Invalid options (as for `serve()`) throw `std::invalid_argument`.

**The reply.** `send_reply(control, status, bound)` writes one reply. An inbound that sniffs the client's first bytes
before choosing an outbound replies `reply::success` at once; one that connects first replies with the outcome,
mapping the outbound's error with `to_reply()` (`connection_refused`, `host_unreachable`, `ttl_expired` for a
timeout, `denied` for `operation_not_permitted`, `failure` for anything else). A failure reply leaves the connection
open; close it after. BIND sends a second reply for the accepted peer the same way. Until the reply the client only
waits, so an inbound that defers it bounds the outbound's setup itself (with `with_deadline`, for example) and answers
`ttl_expired` when that runs out.

<!-- snippet: socks5-inbound -->
```cpp
auto request = co_await proxy::accept_request(std::move(socket));
if (request.cmd != proxy::command::connect)
{
    co_await proxy::send_reply(request.control, proxy::reply::command_unsupported);
    co_return;
}
// The router picks an outbound from request.target, request.user and request.source; here a direct one.
auto outbound = co_await as_result(tcp::connect(request.target.host, request.target.port));
if (!outbound)
{
    // connection_refused, host_unreachable, ttl_expired (a timeout) ...
    co_await proxy::send_reply(request.control, proxy::to_reply(outbound.error()));
    co_return;
}
const auto local = outbound.value().local_endpoint();
const proxy::address bound{local.address, local.port};
co_await proxy::send_reply(request.control, proxy::reply::success, bound);
co_await relay(request.control, outbound.value());
```

**UDP ASSOCIATE.** `server_udp_association::open(request, options)` binds the relay socket (on the control
connection's local address unless `options.local` says otherwise), sends the success reply with its address and
takes over `request.control`. `request.cmd` must be `command::udp_associate` (`std::invalid_argument`). The client's
declared address is resolved if it is a host name; a wildcard one means `request.source`, which over a non-TCP
transport the caller sets first (with `options.local`); without them `open` throws `std::invalid_argument` and
sends nothing, so the request can still be answered. A later failure before the reply is answered with its reply
code and thrown, and the control connection stays in `request`.

`receive()` returns each complete datagram the client sends as a `client_datagram`: its `target` the destination as
the client named it, and its `source`. Only the client is heard: datagrams from another address than the declared
one (or `source`), from another port than a declared nonzero one, truncated or malformed packets are dropped.
Fragments are reassembled (at most 127 within 5 seconds) or, with `reassemble = false`, dropped; GSS-API protection
negotiated on the control connection is removed.

**The client's endpoint.** When the request declared an IP literal and a port, that endpoint is the client's from the
start (RFC 1928): `client_endpoint()` returns it and `send_to` reaches it before any datagram (a link-local IPv6
address takes the scope of `request.source`). The authenticated client thereby chooses where datagrams the
application sends unsolicited go, as RFC 1928 intends; an application that pushes such datagrams accounts for that.
A wildcard address or port 0, which most clients send, leaves it open: anyone behind the client's address (another
host behind the same NAT) could send first. `receive()` therefore does not fix it; the application calls
`accept_client(datagram.source)` for the first datagram its policy lets through, as `serve()` does once it has
forwarded one, and from then on datagrams from other endpoints are dropped. `accept_client` returns false, changing nothing, for an endpoint the filter does not
admit or once another one is fixed. Until an endpoint is known, `send_to` throws `std::errc::not_connected`.

`send_to(bytes, peer)` sends a datagram to the client as from `peer`, protected and, if it does not fit one packet,
fragmented; any number of sends may be outstanding, and they leave in the order they start.
`receive_from(buffer)` copies a datagram into `buffer`, reports its destination as the sender and, having no policy
of its own, `accept_client`s the datagram's source, so the first one fixes the client's endpoint. With `send_to`,
`close()` and `context()` the association is a `datagram_transport<server_udp_association, address>` whose peers are
the destinations, ready for an `any_datagram_transport<address>` or a generic relay to an outbound's datagram path.

The association ends when either end of the control connection closes: a pending or later `receive()` then throws
`std::errc::operation_canceled` and `is_open()` is false, whatever ended the control stream (an application stream
may throw any exception). `close()`, or destroying the association, closes the relay
socket and the control connection. A cancelled `receive()` leaves it usable. Idle expiry, destination policy and
rate limits are the application's, as `serve()`'s are its own; `serve()` itself is built on these pieces.

## Wire format and errors

`handshake_options` sets the frame sizes (`max_greeting_bytes`, `max_auth_bytes`, `max_request_bytes`) and phase
timeouts (`negotiation_timeout`, `authentication_timeout`, `request_timeout`) in the table above.

The SOCKS5 codec is in `proxy::socks5::wire`, for tools and custom relays; the client and server use it
internally. Its functions take wire bytes as `std::span<const std::byte>` and return them as
`std::vector<std::byte>` (`encode_udp` returns one vector per fragment); credentials stay text. `frame_size(phase,
bytes)` gives the next required prefix length without consuming input. `greeting`, `select_method`,
`encode_credentials`/`decode_credentials`, `encode_request`/`decode_request` (a `request_frame`) and
`encode_reply`/`decode_reply` (a `reply_frame`) cover the TCP messages; an empty host encodes as `0.0.0.0`.
`decode_udp` returns a `udp_fragment` that borrows its input payload as a span. `encode_udp(target, data, mtu)`
throws `std::invalid_argument` for an MTU above 65,535 or below the header size and `std::system_error`
(`message_size`) for data that needs more than 127 fragments. `reassembler(limit, timeout)` takes a limit up to
65,535 bytes and a timeout from five seconds to 24 hours (`std::invalid_argument` otherwise); `push` returns an
owned datagram when the sequence is complete. A gap, changed destination, expired deadline or size violation
discards the queue. Malformed peer input throws `std::system_error` with `protocol_error` or the mapped reply code;
invalid caller values throw `std::invalid_argument`.

`make_error_code(reply)` maps the nine replies in wire order to success, I/O error, permission denied, network
unreachable, host unreachable, connection refused, timeout, operation unsupported and address family unsupported.
`reply` is an error code enum, so `std::error_code error = proxy::reply::denied;` compiles.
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
`max_payload_size()` reports the tunnel's limit and oversize sends throw `std::system_error` with
`std::errc::message_size`.

When an HTTP/3 request finishes through a CONNECT-UDP tunnel, cancellation of the relay preserves the response
even if a pending capsule write resets the tunnel stream.

`connect_udp_template` expands and parses the configured path and query, including comma-separated simple
expressions such as `{target_host,target_port}`. Decimal ports can have leading zeros. The default pattern is
`default_connect_udp_template` (`/.well-known/masque/udp/{target_host}/{target_port}/`); `expand(target)` builds a
path and `parse(path)` returns the target or nothing. Between the two variables the pattern needs a character that an
expanded host or port never contains, such as `/`, `,` or `&`, so that every path splits in one place. An invalid
pattern throws `std::invalid_argument`, also when a chain's `connect_udp_path` is used.

The server uses `connect_udp(options)` and shares its session limit across handler copies. It normalizes numeric
literals, including IPv4-mapped IPv6, before calling `authorize`. Candidate numeric endpoints must pass
`authorize_endpoint` or, when unset, the allow decision from `authorize`. The endpoint check uses only the allow decision. Idle expiry or a terminal UDP error ends the session and releases its HTTP stream.
When the client's stream or connection ends, the datagrams already received from it are still sent to the target,
within a 100 ms linger.
A missing or truncated Context ID is a protocol error. Unrecognized nonzero Context IDs are ignored. It returns 400 for malformed
targets, 403 for policy rejection, 407 for failed authentication, 502 for unavailable destinations or
DNS failures, and 503 when the session limit is reached. `authenticate`, `authorize` and `authorize_endpoint` may
be plain functions or coroutines. An empty `authorize` allows only authenticated callers (an `authenticate`
callback is set) and denies everything otherwise, matching the SOCKS rule that an unauthenticated server needs a
policy; there is no loopback exception, because a handler does not know its listener.
`udp_dns_transport(chain)` supplies a UDP upstream for a DNS resolver with explicitly configured servers.
See [CONNECT-UDP](../../guides/connect-udp.md). IP packets go through [CONNECT-IP](connect-ip.md) the same way:
`chain::connect_ip(scope)` and the `connect_ip(options)` handler.
