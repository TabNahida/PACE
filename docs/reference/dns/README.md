# DNS (`pace/dns.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

Enable `--dns=y` and depend on `pace_dns` for the native asynchronous stub resolver. It consults numeric addresses
and the hosts file for address lookups, then asks the configured recursive servers. Network I/O, retries and
deadlines run on the reactor. Reading system configuration and the hosts file is synchronous.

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

### `resolve`

Use `dns::resolve(hostname, family, options)` for a single lookup on the running context. An overload takes an
explicit context as its first argument. The task owns its inputs. The default family is `family::any`, which
queries IPv4 and IPv6 concurrently. A successful `dns::result` has a `canonical_name` and at least one deduplicated
numeric address. To connect, use `tcp::connect(hostname, port, client_options)`. It starts both DNS queries, gives
IPv6 up to 50 ms to answer when IPv4 arrives first, then alternates available families and staggers pending TCP
attempts by 250 ms. The first successful socket is returned after the losing attempts unwind.

### `resolver`

An explicit resolver accepts concurrent `resolve` and `query` calls on its owning context. Call `cancel()` to cancel
all active queries, or cancel an individual task through its inherited token. Destruction also cancels outstanding
work. The context must outlive the tasks. Use `context()` to get the owner.

### `query`

`resolver.query(name, record_type)` returns an `answer` with its canonical name and a vector of matching IN records.
Each record includes its owner, type, TTL in seconds and typed data.

| Record type | Value in `record::data` |
|:--|:--|
| A, AAAA | Numeric address string |
| CNAME, PTR | Target name string |
| TXT | Vector of binary strings, preserving the segment boundaries |
| MX | `mail_exchange` with preference and exchange |
| SRV | `service_location` with priority, weight, port and target |
| HTTPS, SVCB | `service_binding` with priority, target and ordered key/value parameters in wire format |

The resolver follows CNAME chains for address and typed queries. Asking for CNAME itself returns the alias record.
A trailing dot makes a name absolute. Use an address's reverse DNS owner name for PTR queries.

### `options`

| Member | Behavior |
|:--|:--|
| `servers` | Empty uses system configuration. A comma-separated list of numeric endpoints, e.g. `127.0.0.1:5353,[::1]:5353`, overrides it and selects exact-name lookups |
| `timeout` | Total lookup budget including retries, 5 s by default, in (0, 24 h] |
| `tries` | Optional attempts per server, 1–10. Empty inherits system attempts (fallback 2) |
| `randomize_case` | Randomizes ASCII letter case in questions and requires a case-exact echo. Default false |
| `max_ttl` | Positive and negative cache lifetime cap, default 1 h. Zero bypasses the cache |
| `shared_cache` | Optional explicit `dns::cache` constructed with an `io_context` or `runtime` |
| `upstream` | Optional encrypted transport, with explicit numeric bootstrap servers |

On Unix the resolver reads nameserver, search/domain, ndots, timeout, attempts and rotate from `/etc/resolv.conf`.
macOS also reads global DNS settings through SystemConfiguration. Windows uses active adapters' DNS servers and
suffixes from GetAdaptersAddresses. The hosts file is consulted on all three platforms.

The default transport sends EDNS0 queries with a random ID and source port. It verifies the responding endpoint
and echoed question. A truncated UDP reply is retried over TCP. A resolver retains an idle TCP connection per
server for later fallbacks. Both one-shot and persistent resolvers use the runtime cache (context-local for a
standalone reactor). Entries are scoped to the upstream configuration. Positive entries expire at the shortest
TTL in the answer chain. Negative entries use the enclosing SOA's TTL and MINIMUM.

## DNS over TLS

Enable both `--dns=y` and `--native_tls=y`, then depend on `pace_dns_encrypted`. Set
`options.upstream = dns::dns_over_tls("resolver.example", tls_config)` and set `options.servers` to the resolver's
numeric address. The default port is 853. Supply private CA roots through `tls::config::trust` when appropriate.
TLS authentication and transport failures are returned to the caller.

### `error_category`

DNS failures throw `std::system_error` in `dns::error_category()` (named `pace.dns`). Common numeric values are
1 for no data, 3 for SERVFAIL, 4 for NXDOMAIN, 6 for REFUSED and 10 for a malformed response. Cancellation
and deadline expiry use `std::errc::operation_canceled` and `std::errc::timed_out`. Invalid options and names throw
`std::invalid_argument`. Running on the wrong context throws `std::logic_error`.

See the [DNS and TLS tutorial](../../tutorial/10-tls-and-dns.md) and [TCP reference](../net/tcp.md).
