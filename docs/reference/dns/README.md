# DNS (`pace/dns.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

Enable the `dns` config (`dns = true`) for PACE's asynchronous stub resolver. It consults numeric addresses
and the hosts file for address lookups, then asks the configured recursive servers. Network I/O, retries and
deadlines run on the reactor. Reading system configuration and the hosts file is synchronous.

| Header | Contents |
|:--|:--|
| `<pace/dns.hpp>` | Everything below |
| `<pace/dns/resolver.hpp>` | `resolver`, `resolver_options`, `resolution`, `address`, `family`, `cache`, `transport`, `custom_transport`, `custom_dns_transport`, `plaintext_transport`, `errc`, `resolve`, `async_resolve`, `default_servers`, `set_default_servers` |
| `<pace/dns/records.hpp>` | `record_type`, `to_string`, `record`, `answer`, `name_server`, `start_of_authority`, `mail_exchange`, `service_location`, `service_binding`, `service_parameter`, `caa_property`, `tls_association` |
| `<pace/dns/encrypted.hpp>` | `dns_over_tls`, `dns_over_https`, `dns_over_quic` and their options, in builds with PACE TLS |

## Synopsis

```cpp
#include <pace/dns.hpp>

pace::task<void> lookup(pace::io_context& io)
{
    pace::dns::resolver resolver(io);
    auto addresses = co_await resolver.resolve("example.com.");
    auto bindings = co_await resolver.query("example.com.", pace::dns::record_type::https);
}
```

### `resolve` and `async_resolve`

Use `co_await dns::async_resolve(hostname, family, options)` for a single lookup on the running context. An overload
takes an explicit context as its first argument. The task owns its inputs. On a plain thread, the blocking
`dns::resolve(hostname, family, wait, options)` runs the same lookup on a fresh context within the
`blocking_options` budget (30 seconds by default) and throws `std::logic_error` inside a running context. The
default family is `family::any`, which
queries IPv4 and IPv6 concurrently for the same search candidate. Once one family succeeds, the resolver
waits up to 50 ms for the other, shortened to half the remaining lookup budget. If the grace period expires, a cacheable sibling query continues in the background.
A successful `dns::resolution` has a `canonical_name` and at least one deduplicated
numeric address, each a `dns::address` whose `type` is `family::ipv4` or `family::ipv6`. Its `ttl`
(`std::chrono::seconds`) is the smallest TTL of the address records and of the CNAMEs that led to them, over both
families for `family::any`, so that a caller can cache the result itself. On a cache hit it is the remaining
lifetime, bounded like a record's TTL by the reader's cache cap. Numeric addresses, `localhost` names and hosts-file
entries report zero. To connect, use `tcp::connect(hostname, port, client_options)`. It starts both DNS queries, gives
IPv6 up to 50 ms to answer when IPv4 arrives first, then alternates available families and staggers pending TCP
attempts by 250 ms. The first successful socket is returned after the losing attempts unwind.

### `resolver`

An explicit resolver accepts concurrent `resolve`, `query` and [`exchange`](#exchange) calls on its owning context. Call `cancel()` to cancel
all active calls, or cancel an individual task through its inherited token. Destruction also cancels active calls.
A detached cache refresh can finish after its resolver is destroyed. The context must outlive the tasks. Use `context()` to get the owner.
Like `close()` on a socket, `cancel()` and the destructor must run on the owning context (or while it is not running);
they do not check their thread. A resolver is movable: the moved-to resolver owns the lookups, and a moved-from
resolver may only be destroyed, assigned to, or asked `context()` and `cancel()`. Assigning to a resolver first
cancels its own lookups.

### `query`

`resolver.query(name, record_type)` returns an `answer` with its canonical name and a vector of matching IN records.
Each record includes its owner, type, TTL (`std::chrono::seconds`) and RDATA. On a cache hit, the TTL is
bounded by the remaining lifetime of the chain and the reader's cache cap.

`record_type` can hold an unnamed 16-bit code. For example, use `static_cast<record_type>(65280)` for a
private type. `dns::to_string(type)` returns the uppercase mnemonic for a named type and a decimal name
such as `TYPE65280` otherwise. The resolver follows aliases and caches opaque answers like any other type.
See [RFC 3597](https://www.rfc-editor.org/rfc/rfc3597#section-5).

`query` requires one data type. Reserved codes 0 and 65535, OPT, TKEY, TSIG, IXFR, AXFR, MAILB, MAILA
and ANY throw `std::invalid_argument` before a query is sent. Use [`exchange`](#exchange) to forward an ANY
query. Neither API supports zone transfers. See [RFC 6895](https://www.rfc-editor.org/rfc/rfc6895#section-3.1).

| Record type | Accessor | Returned value |
|:--|:--|:--|
| A, AAAA | `as_address()` | Numeric address string |
| NS | `as_ns()` | `name_server` with the server name in `target` |
| CNAME, PTR | `as_name()` | Target name string |
| SOA | `as_soa()` | `start_of_authority` with `mname`, `rname`, `serial`, `refresh`, `retry`, `expire` and `minimum` |
| TXT | `as_txt()` | One `std::vector<std::byte>` per character-string, preserving the segment boundaries |
| MX | `as_mx()` | `mail_exchange` with preference and exchange |
| SRV | `as_srv()` | `service_location` with priority, weight, port and target |
| TLSA | `as_tlsa()` | `tls_association` with `usage`, `selector`, `matching_type` and binary `association_data` |
| HTTPS, SVCB | `as_service_binding()` | `service_binding` with priority, target and ordered `service_parameter` key/value pairs; each value is the wire-format `std::vector<std::byte>` |
| CAA | `as_caa()` | `caa_property` with `flags`, original `tag` spelling and binary `value` |
| Other data types | `as_raw()` | A `std::vector<std::byte>` with the original RDATA octets, including any legacy compression pointers relative to the reply |

Accessors return a borrowed pointer, or `nullptr` for another type. A non-null `as_raw()` can point to an
empty vector when RDLENGTH is zero. Since 1.5, an optional immutable `record::extension` holds NS, SOA,
CAA, TLSA and opaque RDATA. For these records `record::data` contains its default empty string.
Its five alternatives are unchanged, so existing exhaustive `std::visit` calls still compile.
Use accessors for new types and rebuild code that passes records across a binary boundary.

NS and SOA names may be compressed. SOA `rname` stays in DNS name form and the four intervals are in
seconds. Only authority-section SOAs supply the negative cache lifetime. A direct SOA answer keeps its
own TTL. See [RFC 1035](https://www.rfc-editor.org/rfc/rfc1035#section-3.3.13).

CAA tags must contain at least one ASCII letter or digit and can contain only those characters. The
value may be empty. TLSA requires three code octets and nonempty association data. PACE preserves
unrecognized codes and leaves digest lengths, DNSSEC validation and certificate policy to the caller.
See [RFC 8659](https://www.rfc-editor.org/rfc/rfc8659#section-4.1) and
[RFC 6698](https://www.rfc-editor.org/rfc/rfc6698#section-2.1).

Decoded names
use decimal escapes such as `\046` for dots inside a label. Input also accepts a backslash followed by a
non-digit, so `www\.test.example` has two labels. With case randomization enabled, the resolver verifies the
wire spelling and restores the original question case in the answer.
On `service_binding`, `alpn()` returns the advertised protocol IDs and `ipv4hint()` and `ipv6hint()` return
numeric address strings. These lists are empty when the parameter is absent. `port()` returns an optional
port, and `ech()` returns an optional `std::span<const std::byte>` over the ECHConfigList including its length prefix.
The view borrows from the record. In ServiceMode, unknown keys remain available in `parameters`. A malformed parameter in a
requested ServiceMode answer causes a malformed-response error. AliasMode ignores the parameter list. The
decoder accepts compressed SRV targets and requires uncompressed SVCB and HTTPS targets. [RFC 9460](https://www.rfc-editor.org/rfc/rfc9460),
[RFC 9848](https://www.rfc-editor.org/rfc/rfc9848)

The resolver follows CNAME chains for address and typed queries. Asking for CNAME itself returns the alias record.
Names ending in the label `localhost` resolve locally to `127.0.0.1` or `::1` for address queries.
Names ending in the label `onion` return NXDOMAIN locally. These rules also apply to CNAME targets.
A trailing dot makes a name absolute. Use an address's reverse DNS owner name for PTR queries.

### `exchange`

```cpp
task<std::vector<std::byte>> resolver::exchange(std::span<const std::byte> message);
```

Forwards a complete DNS query message, for example one that a DNS hijack received from a client, and returns the
upstream's reply message. The query can ask for any type (NS, SOA, CAA, DS...) and carry any flags and EDNS
options, including the DO bit; it must have opcode QUERY and exactly one question of class IN, and must not be a
zone transfer (AXFR or IXFR, whose answer is a stream of messages), otherwise `std::invalid_argument` is thrown. The
message is copied before the call returns.

The query goes to the configured servers through the configured upstream and transport, with the same tries,
attempt timeout, server rotation and opportunistic plaintext fallback as `query`. Each attempt replaces the message
ID with a random one (zero over DoH and DoQ) and checks that the reply carries that ID and the same question, as
`query` does; a FORMERR or NOTIMP reply without a question matches by its ID. The new ID invalidates a SIG(0)
signature; TSIG carries the original ID and survives. The query is otherwise sent as given: no case randomization
and, over plaintext DNS, no other change. Over DoT, DoH and DoQ, an OPT record that ends the message and has no
padding option is extended with EDNS padding to a multiple of 128 bytes, and over DoH and DoQ its UDP payload size
is raised to 65535, as for the resolver's own queries. A truncated UDP reply is retried over TCP; when TCP is not
available (a `custom_dns_transport` without `open_stream`), the truncated reply is returned, with the TC bit set if
the datagram path cut it short. A reply over TCP, DoT, DoH or DoQ can be larger than the UDP payload size the client
advertised: a hijack that answers over UDP must truncate it itself.

The reply is returned byte for byte as it arrived, with the caller's ID put back. Only its structure is checked
(header, question, record and RDLENGTH bounds, OPT), so record data that `query` would reject is passed on.
NOERROR and NXDOMAIN replies are returned at once. A reply with another RCODE (SERVFAIL, REFUSED, FORMERR...) moves
on to the next server or try, as a lookup does, and the last such reply is returned if no server answers with
NOERROR or NXDOMAIN, so the caller can relay the upstream's error. Only when no server returns a matching reply does
`exchange` throw what the last attempt failed with: `dns::errc::bad_response` for a malformed reply or one over a
stream that does not match the query, `std::errc::timed_out` (non-matching UDP datagrams are ignored, as for
lookups) or another transport error.

`exchange` neither reads nor fills the cache, does not share requests between calls, and does not apply the search
list, the hosts file or the local answers for `localhost` and `onion` names.

### `resolver_options`

`dns::resolver_options` is an aggregate; set it with designated initializers in this order. Invalid values throw
`std::invalid_argument` from the resolver constructor.

| Member | Behavior |
|:--|:--|
| `servers` | `std::vector<std::string>`, one numeric endpoint per element, e.g. `{"127.0.0.1:5353", "[::1]:5353"}`; never hostnames. An omitted port selects 53, or the encrypted upstream's port. Empty uses the [system configuration](#system-configuration). Explicit servers replace the whole system configuration: the platform's search list, `ndots` and attempt options are not read, so names are looked up exactly as given |
| `upstream` | Optional upstream transport (`dns_over_tls`, `dns_over_https`, `dns_over_quic`, [`custom_dns_transport`](#custom-transports), `proxy::udp_dns_transport`). DoT, DoQ and custom transports require numeric server addresses |
| `plaintext` | `plaintext_transport::udp_with_tcp_fallback` (default) or `plaintext_transport::tcp` for plaintext DNS |
| `timeout` | Total lookup budget including retries, 5 s by default, in (0, 24 h] |
| `tries` | `std::optional<unsigned>` attempts per server, 1–10. Empty: the platform's attempts with the default servers, otherwise 2 |
| `tcp_idle_timeout` | Idle lifetime cap for persistent DNS connections, default 10 s, in (0, 24 h] |
| `randomize_case` | Randomizes ASCII letter case in questions and requires a case-exact echo. Default false |
| `max_ttl` | Positive and negative cache lifetime cap, default 1 h. Zero bypasses the cache |
| `shared_cache` | `std::optional<dns::cache>`: an explicit cache constructed with an `io_context` or `runtime`. Copies of a `cache` share it |

Address lookups check the supplied name in the platform hosts file before expanding search domains.
A root suffix (`.`) places the bare name at that position in the search list. TCP and HTTP/3 race addresses
from the first candidate that resolves.

### System configuration

A resolver without `servers` or `upstream` reads the system configuration when a lookup first needs a server:

| Platform | Servers, search list and options |
|:--|:--|
| Linux, FreeBSD | `nameserver`, `search`/`domain` and the `ndots`, `timeout`, `attempts`, `rotate` and `no-rotate` options from `/etc/resolv.conf`; other options are ignored |
| macOS | `/etc/resolv.conf`, overlaid by the global servers and search list from SystemConfiguration; libresolv's servers when SystemConfiguration has none |
| iOS | `/etc/resolv.conf` if readable, overlaid by the servers, search list and `ndots` that libresolv (`res_ninit`, `res_getservers`) reports for the active network |
| Windows | The DNS servers of active adapters, deduplicated by address and interface scope, without the three legacy site-local placeholders; the global search list, primary DNS suffix and connection suffixes in that order |
| Android | No servers: see below |

Where no server is found, the resolver uses `127.0.0.1:53`. The hosts file is `/etc/hosts` (on Android, the
`/system/etc/hosts` it links to) or `%SystemRoot%\System32\drivers\etc\hosts`.

`dns::set_default_servers(servers)` replaces the platform's servers for every resolver without `servers` or
`upstream`, including the resolvers PACE creates internally (proxy servers, proxy host names, URL helpers). It
takes a list in the `resolver_options::servers` format and throws `std::invalid_argument` for an invalid entry,
leaving the previous servers in place. The search list and options still come from the platform. Lookups that
start after the call use the new servers; an empty list returns to the platform's servers. `dns::default_servers()`
returns the list last set (empty when the platform's servers are used). Both are thread-safe. This is PACE's only
process-wide setting: it applies to every runtime and context in the process.

**Android** has no `/etc/resolv.conf`, and since API level 26 no native API reports the network's DNS servers.
Pass the active network's `LinkProperties.getDnsServers()` (from `ConnectivityManager`) to
`dns::set_default_servers`, and again when the network changes, or set `resolver_options::servers` on each resolver. Until
then, a lookup that needs a server throws `std::system_error` with `std::errc::not_supported` and a message naming
these two APIs; numeric addresses, `localhost` names and hosts-file entries still resolve. Inside a `VpnService`,
pass the servers of the underlying network, or those your tunnel provides.

The default transport sends EDNS0 queries with a random ID and source port. It verifies the responding endpoint
and echoed question. If a plaintext server returns FORMERR without an OPT record, the resolver retries once
without EDNS within the same attempt deadline. A truncated UDP reply is retried over TCP. Concurrent TCP fallbacks to the same server share a connection and can receive replies out of order.
The resolver closes an idle connection after `tcp_idle_timeout`. It also replaces a pipeline after two consecutive
sent queries time out or 64 sent queries have been abandoned with their replies still outstanding. Both one-shot and persistent resolvers use the runtime cache (context-local for a
standalone reactor). Entries are scoped to the upstream configuration. Positive entries expire at the shortest
TTL in the answer chain. Negative entries use the smaller of the enclosing SOA's TTL and MINIMUM. NXDOMAIN
covers all record types for the missing name. NODATA covers only the requested type. Concurrent misses for
the same question, upstream and retry settings share a request across workers, including with a zero
TTL cap. Each subscriber keeps its own deadline. When the last subscriber cancels, the upstream query is cancelled unless a dual-stack grace
period has already left the fetch running to refresh the cache.

## DNS over TLS

Enable `dns = true` and PACE TLS to build the encrypted transports. Enable PACE TLS directly with
`tls = true` or through `quic = true` or `http3 = true`. Set
`resolver_options::servers` to the upstream's numeric addresses. Specify the TLS authentication name without a trailing dot, for example
`resolver.example`. The default DoT port is 853. Custom DoT ports must be distinct from the
plaintext port and port 53. See [RFC 7858](https://www.rfc-editor.org/rfc/rfc7858).

- **Strict (default)**. Set `options.upstream = dns::dns_over_tls("resolver.example", tls_config)`. The third
  argument, `dns::dot_options`, holds `profile` (`privacy_profile::strict` by default) and `plaintext_port`.
  Every connection must authenticate the configured TLS name. PACE TLS uses system trust by default.
  Use `tls::config::trust` for private CA roots or the TLS pin or verification callback for a custom trust
  policy. TLS authentication or connection failure can exhaust the lookup's retries and fails the lookup.
- **Opportunistic (explicit opt-in)**. Pass `{.profile = dns::privacy_profile::opportunistic}` as the third argument. With a
  peer name and verification enabled, the resolver attempts authenticated TLS and retries without verification if
  certificate authentication fails. Pass an empty name for TLS without authentication or SNI. If TLS cannot be
  established, the resolver can send plaintext DNS to the same numeric address on port 53, or on the separate
  `dot_options::plaintext_port`. Plaintext uses the usual UDP/TCP policy. TLS connection setup gets half the upstream attempt
  budget so plaintext has time to complete. A DNS error or malformed response on an established TLS connection
  is handled as a DNS failure. Opportunistic lookups can expose queries and accept forged responses.
  Choose the strict profile when the network must authenticate and encrypt DNS. See
  [RFC 8310](https://www.rfc-editor.org/rfc/rfc8310).

Each persistent `dns::resolver` keeps up to one idle DoT connection per upstream endpoint. Concurrent exchanges
can open separate connections. DoT queries carry a zero-length EDNS0 Keepalive request and are padded to a
multiple of 128 bytes before adding the two-byte TCP length prefix. A server's advertised timeout can shorten
the local idle cap, and a zero timeout closes the connection after the reply. An absent Keepalive response uses
`tcp_idle_timeout`. The resolver reconnects if the peer closed an idle connection. See
[RFC 7828](https://www.rfc-editor.org/rfc/rfc7828) and [RFC 8467](https://www.rfc-editor.org/rfc/rfc8467).

## DNS over HTTPS

Enable `dns` and `tls`, with `http2 = true, tls = true` for HTTP/2 and `http3 = true` for HTTP/3.
Set `options.upstream` to `dns::dns_over_https("https://resolver.example/dns-query{?dns}", tls_config)`.
The HTTPS host identifies the peer for certificate verification. `resolver_options::servers` can supply numeric addresses.
If it is empty, DNS queries use a background system lookup to bootstrap the HTTPS host. Callers can stop
waiting at their deadline. The transport shares successful addresses for one minute and retries failed
bootstraps on a later query.

POST sends an `application/dns-message` body and expands the template with no `dns` value. Set
`doh_options::method = doh_method::get` to send unpadded base64url instead. The template supports
`{?dns}`, `{&dns}` and `{dns}` in the request target. Both methods request and require an
`application/dns-message` response and pad the DNS message to a multiple of 128 bytes using EDNS.

The resolver multiplexes queries on an existing connection. With both protocols built,
`doh_options::prefer_http3` (default true) races HTTP/3 setup against HTTP/2 TLS. Each protocol can
complete within the same attempt budget. HTTP/3 must open its control and QPACK streams within 250 ms
of its handshake, subject to the query deadline. Cancellation during setup leaves no connection in the pool.
If the peer explicitly refuses an unprocessed request, the resolver can resend the same query once on a new
connection within the attempt budget.

The HTTP/2 transport uses `tls::config` directly, including ECH, TLS version and group selection, OCSP,
client certificates, and ticket settings. HTTP/2 is selected when a client identity or TLS 1.2 is configured.
An HTTP/3-only build requires TLS 1.3 and server authentication.

Positive and negative cache lifetimes are capped by HTTP `max-age`, when present, and reduced by `Age`.
`no-store` and `no-cache` prevent reuse.
[RFC 8484](https://www.rfc-editor.org/rfc/rfc8484), [RFC 8467](https://www.rfc-editor.org/rfc/rfc8467)

## DNS over QUIC

Enable `dns` and `quic = true` (also enabled by HTTP/3).
Set `options.upstream = dns::dns_over_quic("resolver.example", tls_config)` and put numeric bootstrap addresses in
`resolver_options::servers`. An omitted port selects 853. The resolver uses ALPN `doq` and opens a bidirectional stream for
each query. It sends a zero message ID, EDNS padding and a two-byte length prefix, then finishes its write side.
It reuses the connection for concurrent queries and closes it after `tcp_idle_timeout` of inactivity.
For malformed responses it closes with `DOQ_PROTOCOL_ERROR`. After a complete response it waits up to
100 ms for FIN. If the grace period expires, it returns the answer and closes the connection with
`DOQ_PROTOCOL_ERROR`. A peer close while opening a stream can be retried on another attempt or server.
On caller cancellation, it resets an open query stream with `DOQ_REQUEST_CANCELLED`.

To permit 0-RTT, set `doq_options::allow_early_data = true` and give the TLS configuration a nonzero
`max_early_data`. The resolver can remember an authenticated ticket and use it for a replay-safe standard query
on reconnection. Metaqueries never use 0-RTT. See
[RFC 9250](https://www.rfc-editor.org/rfc/rfc9250).

Both transports default to `privacy_profile::strict`. To opt into opportunistic privacy, set `profile` to
`privacy_profile::opportunistic` in the transport's options. The resolver can retry a certificate authentication
failure without verification. This encrypted retry omits client credentials and OCSP requests. If encrypted setup fails, the
resolver can try plaintext DNS at the same numeric address
on the separate `plaintext_port` (default 53). The encrypted setup uses half the attempt budget. Established
exchanges and 0-RTT attempts keep using the encrypted transport's error path. Choose the strict profile when
queries must stay encrypted and authenticated.

## Custom transports

```cpp
struct custom_transport
{
    std::function<task<any_datagram_transport<udp::endpoint>>(const udp::endpoint& server)> open_datagram{};
    std::function<task<any_stream>(const tcp::endpoint& server)> open_stream{};
};

std::shared_ptr<const transport> custom_dns_transport(custom_transport via);
// and a `custom_transport via` member at the end of dot_options, doh_options and doq_options
```

A DNS server can be reached through an application's own outbound, such as a proxy protocol client, a VPN tunnel
or a socket bound to one interface, instead of PACE's sockets. `dns::custom_transport` says how: `open_datagram`
returns a datagram path to a server as a [`pace::any_datagram_transport<udp::endpoint>`](../net/transports.md), and
`open_stream` returns a connected byte stream to it as a [`pace::any_stream`](../net/transports.md). A
`udp::socket`, a `tcp::stream` and any type modelling `datagram_transport` or `byte_stream` convert to these.

- **Plaintext DNS**: `resolver_options::upstream = dns::custom_dns_transport(via)` with numeric
  `resolver_options::servers` (an omitted port selects 53). Each UDP query opens one path with `open_datagram`,
  sends the query and waits for the reply from the server's address and port; other datagrams are ignored. A
  truncated reply is retried over TCP through `open_stream`. `plaintext_transport::tcp`, or a `via` without
  `open_datagram`, sends every query over `open_stream`. Each TCP query borrows a whole stream and never overlaps a
  read with a write, so any stream will do; one idle stream per server is kept for later queries until
  `tcp_idle_timeout`, and replaced if the peer closed it. Without `open_stream` a truncated reply fails a lookup
  with `bad_response` (`exchange` returns it), and `plaintext_transport::tcp` throws `std::invalid_argument` from
  the resolver constructor. `custom_dns_transport` throws `std::invalid_argument` when both functions are empty.
- **DNS over TLS**: `dns_over_tls(name, config, {.via = via})` runs TLS, with the same authentication, over
  streams from `via.open_stream`, which must be set (`std::invalid_argument` otherwise).
- **DNS over HTTPS**: `dns_over_https(uri, config, {.via = via})` runs HTTP/2 over TLS over streams from
  `via.open_stream`, which must be set and must return a stream that allows one read and one write at once
  (`supports_concurrent_io()`; another stream is closed and the lookup fails with `std::invalid_argument`, without
  plaintext fallback). HTTP/3 is not used
  and `prefer_http3` is ignored; a build without HTTP/2 throws `std::invalid_argument`. Supply numeric
  `resolver_options::servers` to keep the bootstrap lookup of the HTTPS host off the system resolver.
- **DNS over QUIC**: `dns_over_quic(name, config, {.via = via})` runs each QUIC connection over one path from
  `via.open_datagram`, which must be set. PACE feeds the path's datagrams from the server into the connection and
  sends the connection's packets through it, dropping packets when 64 are already waiting as a congested link
  would. The path is closed when the connection ends, including after `tcp_idle_timeout`, after a 100 ms linger for
  the last packets even if a send never completes.
- **Opportunistic fallback**: with `privacy_profile::opportunistic`, the plaintext fallback goes through the same
  `via`, as `custom_dns_transport` does.

Both functions run on the resolver's context and receive the numeric server endpoint. They run inside the lookup's
cancellation and deadline and must honour them: PACE cannot interrupt an open that ignores them. What they return
need not observe task cancellation: PACE calls its `close()` when it no longer needs it (destruction alone is not
relied on, so an application handle can release its session there), and at once when a query waiting on it is
cancelled or its deadline passes.

A datagram from the path counts only when its reported sender equals the server endpoint (address text, port and
scope ID), as for PACE's own UDP queries. A path should therefore report senders in the same numeric form, and use
a fresh random local port, as PACE does, so that the random ID and port together keep off-path forgeries out.

The cache keys entries by the `transport` object, so resolvers sharing one `custom_dns_transport` (or encrypted
transport with `via`) share cached answers, and different routes to the same server do not. Cached entries do not
own the transport: `via` and its captures are destroyed with the last copy of the options or resolver that uses
them, on that owner's thread.

```cpp
pace::dns::custom_transport via;
via.open_datagram = [&](const pace::udp::endpoint& server) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
{
    co_return co_await outbound.associate_udp(server); // the application's outbound
};
via.open_stream = [&](const pace::tcp::endpoint& server) -> pace::task<pace::any_stream>
{
    co_return co_await outbound.connect(server);
};
pace::dns::resolver plain(io, {.servers = {"192.0.2.53"}, .upstream = pace::dns::custom_dns_transport(via)});
pace::dns::resolver secure(
    io,
    {.servers = {"192.0.2.53"}, .upstream = pace::dns::dns_over_tls("resolver.example", {}, {.via = via})}
);
```

### `error_category`

DNS failures throw `std::system_error` in `dns::error_category()` (named `pace.dns`). The codes are the values of
`enum class dns::errc`, which converts to `std::error_code` (`error.code() == dns::errc::not_found`):
`no_data` (1), `format_error` (2), `server_failure` (3, SERVFAIL), `not_found` (4, NXDOMAIN), `not_implemented`
(5), `refused` (6) and `bad_response` (10, a malformed or mismatched response). `make_error_code(errc)` builds one.
Cancellation and deadline expiry use `std::errc::operation_canceled` and `std::errc::timed_out`. Invalid options and names throw
`std::invalid_argument`. Running on the wrong context throws `std::logic_error`.

See the [DNS and TLS tutorial](../../tutorial/10-tls-and-dns.md) and [TCP reference](../net/tcp.md).

The Windows resolver reserves each randomly selected UDP source port with an exclusive bind. If the port is
already in use on a local interface, it chooses another port.
