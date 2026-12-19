# Configure and run paced

[中文](README.zh.md) · [Sample configuration](pace.toml) · [Gateway behavior](../../docs/reference/gateway/README.md)

`paced` is a foreground HTTP server configured with TOML. The target is off by default.
Only the executable depends on toml++ 3.4.0. The libraries keep their C++20 build.
From the repository root, run the following commands.

```sh
xmake f -m release --paced=y --http1=y -y
xmake build paced
xmake run -w . paced check -c apps/paced/pace.toml
xmake run -w . paced run -c apps/paced/pace.toml
```

Start two HTTP origins on local ports 9001 and 9002. From another terminal, repeat
`curl -H 'Host: localhost' 'http://127.0.0.1:8080/api/items?q=1'`. The origins take turns
receiving `/api/items?q=1`. To try the server without origins, replace the entire
`[[site.proxy]]` section with the following mount, create `public/index.html` next to the
configuration file and request `/`.

```toml
[[site.files]]
prefix = "/"
directory = "public"
```

## Configuration

- Set `listen` to one numeric address and port, such as `127.0.0.1:8080` or `[::1]:8080`.
  Ports range from 1 to 65535. Wildcards may listen on both IPv4 and IPv6.
  `workers` defaults to 1 (1–256). HTTP/1 `max_requests_per_connection` defaults to 1000 (1–10000000).
- Each `[[site]]` needs a nonempty array of `hosts` and at least one route. Use exact names,
  IP addresses or patterns like `*.example.com`, without ports. Unmatched hosts reach an
  empty default site (404). TLS requests outside the certificate coverage may receive 421 first.
- Each `[[site.proxy]]` needs a `prefix` and a nonempty array of `upstreams` URLs.
  The longest whole-segment prefix wins. `strip_prefix` defaults to false. Set `balance` to
  `round_robin` (default) or `least_connections`. Per worker and upstream, `max_connections`
  defaults to 64 (1–1000000). The idle pool defaults to the smaller of that limit and 16.
  `timeout_ms` defaults to 30000 (1–86400000) for buffered exchanges or streamed response
  headers. Response caching is off by default.
- Each `[[site.files]]` needs a `prefix` and `directory`. Publish only small public files.
  Reads are synchronous with an 8 MiB default limit per file. Relative paths start at the
  directory containing the configuration.
- Enable `--dns=y` for hostname origins, `--tls=y` for HTTPS and `--http2=y` for HTTP/2.
  To serve HTTPS, add `[tls]` before the first site. Set `certificate` and `key` to the PEM
  chain and unencrypted private key paths. Override both for a site in `[site.tls]`.
  Without a top-level TLS table the listener serves cleartext HTTP.

## Resource limits and upstreams

Set listener options **before** any table. Times are integer milliseconds from 1 to 86400000.
Explicit byte limits are 1–2147483647. Cache budgets also accept 0, the default.

| Listener option | Default | Meaning |
|:--|:--|:--|
| `max_connections` | unlimited | TCP connections across workers, up to 10000000. Excludes QUIC. |
| `max_request_bytes` | 1 MiB buffered, unlimited streamed | Set one limit on received bodies, including streamed uploads. |
| `accept_timeout_ms` | 5000 | TCP classification, TLS handshake if enabled and first request head |
| `request_timeout_ms` | 300000 | Time to receive the request |
| `send_timeout_ms` | 60000 | Time without progress on a response write |
| `drain_timeout_ms` | 30000 | Time to finish pending requests on shutdown |
| `http3` | false | Requires `--http3=y` and `[tls]`. Also opens UDP on the TCP port and advertises h3 via Alt-Svc. |

Use these settings inside the corresponding `[[site.proxy]]` table. Pool and tunnel capacities
apply separately to each worker and upstream.

| Proxy option | Default | Meaning |
|:--|:--|:--|
| `max_idle_connections` | min(16, max_connections) | Number of idle connections retained, 0 to `max_connections` |
| `max_tunnels` | 32 | Concurrent upgrade handshakes and tunnels, 0–1000000. Zero rejects upgrades. |
| `max_response_bytes` | 8388608 | Upstream body limit. A failure after headers have been sent interrupts the stream. |
| `idle_timeout_ms` | 30000 | Discard older idle connections before reuse |
| `fail_timeout_ms` | 1000 | Passive cooldown for a failing upstream |
| `stream_idle_timeout_ms`, `tunnel_idle_timeout_ms` | 60000, 300000 | Inactivity after a streamed response head or tunnel handshake |
| `stream_timeout_ms`, `tunnel_timeout_ms` | unlimited | Absolute lifetime of a stream or tunnel, even while active |
| `preserve_host` | false | Pass the original Host instead of the upstream authority |
| `forwarded` | `"none"` | Strip incoming identity fields. Generate `"forwarded"`, `"x_forwarded"` or `"both"` if selected. |
| `trusted_proxies` | no trusted peers | Nonempty CIDR list, only with forwarding enabled. Keep and extend the selected fields from these peers only. |
| `upstream_ca` | system roots | PEM trust file for TLS upstreams, relative to the TOML file. Restart after changes. |
| `cache_bytes` | 0 | Shared cache budget for eligible public GET responses on this mount |

For WebSocket, SSE and streamed uploads, use a normal proxy mount. A TLS upstream can use
`https://` and an optional private CA. Leave `trusted_proxies` unset when clients connect directly.
To use both HTTP/2 and HTTP/3, build with `--tls=y --http2=y --quic=y --http3=y`.
For example, use your own certificate files with this configuration.

```toml
listen = "127.0.0.1:8443"
http3 = true
max_request_bytes = 10485760

[tls]
certificate = "certs/chain.pem"
key = "certs/key.pem"

[[site]]
hosts = ["app.example.com"]

[[site.proxy]]
prefix = "/"
upstreams = ["https://127.0.0.1:9443"]
upstream_ca = "certs/origin-ca.pem"
forwarded = "x_forwarded"
```

For `[[site.files]]`, set `index` (default `"index.html"`, empty disables directory indexes),
`max_file_bytes` (default 8388608), `cache_control` (default `"no-cache"`, empty omits the header)
and `cache_bytes` (default 0). The local cache is independent of the outgoing Cache-Control field.
Both cache types have a maximum lifetime of 60 seconds and a 1 MiB object limit. Cached files can
remain visible after edits or removal. Cache budgets cover entries, not total process memory.

## Validation and shutdown

`check` validates configuration, directories, certificates and compiled features without binding
a port or contacting upstreams. Unknown fields, duplicate hosts and invalid settings fail with
a nonzero exit code. `run` also detects bind errors. On POSIX with TLS enabled, SIGHUP reloads certificates only,
retaining the previous set on failure. Restart after editing TOML. SIGTERM or Ctrl+C drains
in-flight requests for up to 30 seconds by default.

The [systemd unit](paced.service) expects `/usr/local/bin/paced` and `/etc/pace/pace.toml`.
It checks the configuration before starting and runs as a dynamic user on an unprivileged port.
Keep files outside home directories and grant that account read access. For private keys use a
dedicated group via `SupplementaryGroups=` and restrict key access to that group. Keep
`TimeoutStopSec` above the configured drain timeout. Only uncomment `ExecReload` for a TLS
deployment. Then `systemctl reload paced` sends SIGHUP. A build without TLS exits on this signal.
Check the journal for the result of the certificate reload.

Run `python3 tests/gateway/paced.py /path/to/paced` for a minimal build. Append `--tls` for a
TLS build and use Python linked with OpenSSL. The macOS system LibreSSL 2.8.3 client failed
PACE's TLS 1.2 EMS and secure renegotiation checks in local testing.
Add `--http3` for a build with HTTP/3. Add `--curl /path/to/curl` to verify negotiated HTTP/2
and, when selected, HTTP/3 with a curl build supporting those protocols.
