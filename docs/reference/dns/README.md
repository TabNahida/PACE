# DNS (`pace/dns.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

Enable the `dns` config (`dns = true`) for the native asynchronous stub resolver. It consults numeric addresses
and the hosts file for address lookups, then asks the configured recursive servers. Network I/O, retries and
deadlines run on the reactor. Reading system configuration and the hosts file is synchronous.

| Header | Contents |
|:--|:--|
| `<pace/dns.hpp>` | Everything below |
| `<pace/dns/resolver.hpp>` | `resolver`, `resolver_options`, `resolution`, `address`, `family`, `cache`, `transport`, `plaintext_transport`, `errc`, `resolve`, `async_resolve`, `default_servers`, `set_default_servers` |
| `<pace/dns/records.hpp>` | `record_type`, `record`, `answer`, `mail_exchange`, `service_location`, `service_binding`, `service_parameter` |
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
numeric address, each a `dns::address` whose `type` is `family::ipv4` or `family::ipv6`. To connect, use `tcp::connect(hostname, port, client_options)`. It starts both DNS queries, gives
IPv6 up to 50 ms to answer when IPv4 arrives first, then alternates available families and staggers pending TCP
attempts by 250 ms. The first successful socket is returned after the losing attempts unwind.

### `resolver`

An explicit resolver accepts concurrent `resolve` and `query` calls on its owning context. Call `cancel()` to cancel
all active calls, or cancel an individual task through its inherited token. Destruction also cancels active calls.
A detached cache refresh can finish after its resolver is destroyed. The context must outlive the tasks. Use `context()` to get the owner.
Like `close()` on a socket, `cancel()` and the destructor must run on the owning context (or while it is not running);
they do not check their thread. A resolver is movable: the moved-to resolver owns the lookups, and a moved-from
resolver may only be destroyed, assigned to, or asked `context()` and `cancel()`. Assigning to a resolver first
cancels its own lookups.

### `query`

`resolver.query(name, record_type)` returns an `answer` with its canonical name and a vector of matching IN records.
Each record includes its owner, type, TTL (`std::chrono::seconds`) and typed data. On a cache hit, the TTL is
bounded by the remaining lifetime of the chain and the reader's cache cap.

| Record type | Accessor | Value in `record::data` |
|:--|:--|:--|
| A, AAAA | `as_address()` | Numeric address string |
| CNAME, PTR | `as_name()` | Target name string |
| TXT | `as_txt()` | One `std::vector<std::byte>` per character-string, preserving the segment boundaries |
| MX | `as_mx()` | `mail_exchange` with preference and exchange |
| SRV | `as_srv()` | `service_location` with priority, weight, port and target |
| HTTPS, SVCB | `as_service_binding()` | `service_binding` with priority, target and ordered `service_parameter` key/value pairs; each value is the wire-format `std::vector<std::byte>` |

The accessors borrow the value from the record and return `nullptr` for another record type. Decoded names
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

### `resolver_options`

`dns::resolver_options` is an aggregate; set it with designated initializers in this order. Invalid values throw
`std::invalid_argument` from the resolver constructor.

| Member | Behavior |
|:--|:--|
| `servers` | `std::vector<std::string>`, one numeric endpoint per element, e.g. `{"127.0.0.1:5353", "[::1]:5353"}`; never hostnames. An omitted port selects 53, or the encrypted upstream's port. Empty uses the [system configuration](#system-configuration). Explicit servers replace the whole system configuration: the platform's search list, `ndots` and attempt options are not read, so names are looked up exactly as given |
| `upstream` | Optional encrypted transport (`dns_over_tls`, `dns_over_https`, `dns_over_quic`, `proxy::udp_dns_transport`). DoT and DoQ require numeric bootstrap addresses |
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
  Every connection must authenticate the configured TLS name. The native engine uses system trust by default.
  Use `tls::config::trust` for private CA roots or the native TLS pin or verification callback for a custom trust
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

Enable `dns` and native TLS, with `http2 = true, tls = true` for HTTP/2 and `http3 = true` for HTTP/3.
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
