# Configure and run paced

[中文](README.zh.md) · [Sample configuration](pace.toml) · [Gateway behavior](../../docs/reference/gateway/README.md)

`paced` is a foreground HTTP server configured with TOML. The target is off by default.
Only the executable depends on toml++ 3.4.0. The libraries keep their C++20 build.
## Run an unpacked binary

Open `manifest.json` to see the target architecture, library requirements and checksums.
From the unpacked directory, try the included [static site](static.toml).

```sh
./paced --version
./paced --features
./paced check -c static.toml
./paced run -c static.toml
```

Visit `http://127.0.0.1:8080/` and stop the server with Ctrl-C. To forward to two origins,
edit `pace.toml` and use that filename for both `check` and `run`. The JSON from `--features`
lists the protocol modules in the binary. Enabling a feature in TOML still requires its build option.

## Build from source

From the repository root, run the following commands.

```sh
xmake f -m release --paced=y --http1=y -y
xmake build paced
xmake run -w . paced check -c apps/paced/pace.toml
xmake run -w . paced run -c apps/paced/pace.toml
```

For TLS, select `--crypto=openssl` (default), `--crypto=openssl4` or `--crypto=aws-lc`
when configuring xmake. `paced --version` shows the PACE version and primary crypto
provider. A build without crypto reports `none`. [Optional Botan signing](../../docs/reference/crypto/README.md)
does not change the TLS provider.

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

## Using PACE from a separate build

Compile `main.cpp` and `observe.cpp` with C++20, toml++ and the installed PACE headers.
Link `pace_http1` and its dependencies with the same feature flags as the library.
The application needs only its own `observe.hpp` and public headers.

To reproduce the [standalone package checks](../../.github/workflows/package.yml), run these commands
from the PACE root on Linux or macOS with a local [repo-xmake](https://github.com/TabNahida/repo-xmake)
checkout. The full process tests use `aioquic` (CI pins 1.9.3).

```sh
export PACE_PACKAGE_REPO=/path/to/repo-xmake
work=$(mktemp -d)
sh scripts/check_paced_standalone.sh minimal "$work/minimal"
sh scripts/check_paced_standalone.sh full "$work/full"
```

Each run installs the current PACE sources into a fresh package directory and builds the
[consumer](../../tests/package/paced.lua) with toml++. The minimal server exposes HTTP/1 only.
The full server also enables OpenSSL, HTTP/2, HTTP/3, DNS and, on Linux, io_uring.
The tests check the exact feature list and exercise the running server.

Use `pace::http::parse_listen_endpoint` to parse a numeric listener without DNS.
Before serving, call `app.observe(sink)` with a shared [gateway observer](../../include/pace/gateway/observer.hpp).
Workers can call `start` concurrently. Copy borrowed values before returning and keep callbacks nonblocking.
Each returned record receives `selected` on upstream selection and `finish` once when the handler exits.
Completion describes the handler outcome. It cannot confirm delivery to the client.
Parse failures before dispatch appear in the connection counters.

## Configuration

- Set `listen` to one numeric address and port, such as `127.0.0.1:8080` or `[::1]:8080`.
  Ports range from 1 to 65535. Wildcards may listen on both IPv4 and IPv6.
  `workers` defaults to 1 (1–256). `max_requests_per_connection` defaults to 1000 (1–10000000)
  and applies to each HTTP/1, HTTP/2 or HTTP/3 connection.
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
| `relay_threshold` | 0 | Set to `131072` to relay known-length 200 replies of at least 128 KiB for bodyless GETs on uncached direct plain HTTP/1.1 routes on POSIX. Truncation after commitment closes the connection. Zero keeps buffering |
| `max_response_bytes` | 8388608 | Upstream body limit. A failure after headers have been sent interrupts the stream. |
| `idle_timeout_ms` | 30000 | Discard older idle connections before reuse |
| `fail_timeout_ms` | 1000 | Passive cooldown for a failing upstream |
| `stream_idle_timeout_ms`, `tunnel_idle_timeout_ms` | 60000, 300000 | Inactivity after a streamed response head or tunnel handshake |
| `stream_timeout_ms`, `tunnel_timeout_ms` | unlimited | Absolute lifetime of a stream or tunnel, even while active |
| `preserve_host` | false | Pass the original Host instead of the upstream authority |
| `upstream_authority` | unset | Set a fixed upstream Host or :authority, e.g. `"backend:8080"`. Incompatible with `preserve_host = true`. The dial address and TLS verification name stay unchanged |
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

## Metrics and access logs

Both outputs are off by default. Place this optional table after the top-level
settings and before the first site. For metrics only, keep just `listen`.
For logs only, omit the table's `listen`.

```toml
[observability]
listen = "127.0.0.1:9090"
access_log = "access.jsonl"
queue_capacity = 4096
log_client_ip = false
```

The admin listener runs on a separate context, accepts at most 32 TCP connections
and requires a different port on `127.0.0.1` or `[::1]`. A bind failure stops startup.
It has no authentication. Keep it local and out of public proxy routes.

```sh
curl http://127.0.0.1:9090/healthz
curl http://127.0.0.1:9090/metrics
```

`/healthz` returns `ok` while the admin listener is serving. It does not check origins.
`/metrics` serves Prometheus text. Scrapes are independent of application traffic.
The site label is the first normalized name in the configuration or `_default`.
Upstream labels add the configured prefix and the one-based upstream index in that
mount. Request paths, arbitrary Host values and client addresses never become labels.

| Series | Meaning |
|:--|:--|
| `paced_tcp_connections_active`, `paced_tcp_connections_total`, `paced_tcp_connections_rejected_total` | Open and admitted application TCP connections and refusals due to capacity. Excludes QUIC and the admin listener. |
| `paced_build_info{crypto="…"}` | Primary crypto provider of this executable, value 1 |
| `paced_upstream_connections_open`, `paced_upstream_connections_idle`, `paced_upstream_connections_created_total` | HTTP/1 connections held, idle and successfully established across workers for each upstream. Open includes idle. An idle socket remains counted until checked out or discarded. |
| `paced_quic_connections_active`, `paced_quic_connections_total`, `paced_quic_accept_errors_total` | Active and cumulative QUIC connections admitted to HTTP/3, and recoverable accept errors surfaced by the listener. Excludes pending handshakes and silently discarded packets. |
| `paced_tls_handshake_failures_total` | Failed TCP TLS handshakes outside graceful shutdown |
| `paced_protocol_errors_total{protocol="http1"}` | Labels are `http1`, `http2` or `http3`. HTTP/1 parser and size rejections, HTTP/2 and HTTP/3 protocol errors on streams and connections. Application response codes and normal peer disconnects are excluded. |
| `paced_requests_total`, `paced_requests_active`, `paced_aborted_total` | Completed handlers by status class, active handlers and exceptional exits |
| `paced_request_duration_seconds` | Cumulative histogram with buckets from 100 µs to 10 s and +Inf |
| `paced_upstream_requests_total`, `paced_upstream_requests_active`, `paced_upstream_aborted_total`, `paced_upstream_request_duration_seconds` | The same handler measurements attributed to the selected upstream. No peer is attributed to a cache hit or refusal before selection. |
| `paced_cache_hits_total`, `paced_upstream_reuses_total` | Proxy cache hits and HTTP/1 upstream connection reuse on the final attempt |
| `paced_access_log_dropped_total`, `paced_access_log_write_failures_total` | Records lost before enqueue and records in batches with write or flush errors |

Use `histogram_quantile(0.99, sum by (le, site) (rate(paced_request_duration_seconds_bucket[5m])))`
for an estimate of the p99 per site. Counters are in-memory and reset on restart.

The access log appends one JSON object per handled request. Each entry includes
Unix completion time in milliseconds, site, method (32 bytes), original path (2048 bytes),
protocol, status, handler duration in microseconds, prefix, upstream index (0 when
unassigned), connection reuse, cache hit and abort flags. The log omits headers,
query, body and client IP by default. `log_client_ip = true` adds the socket peer,
independent of forwarded headers. Paths can contain sensitive information. Keep logs
outside served directories and restrict file permissions.

Direct plain HTTP/1.1 proxy requests on POSIX are timed through downstream write completion or abort.
Their records include `bytes_sent` (final response bytes accepted by TCP, including headers and partial
writes, excluding 1xx), `body_bytes_sent` (payload without chunk framing or trailers) and `relayed`
(whether bounded relay started). Accepted writes do not guarantee delivery. Other paths omit these
fields and stop timing at site handler exit. An abort before a response head uses status 0. Parser failures, admission
rejections and TLS failures before site dispatch do not generate access records.
The log queue accepts 1–65536 pending records. At startup paced reserves space for
two batches so workers can fill one while the writer drains the other. The writer
waits up to 10 ms to coalesce entries. It wakes early at half the queue capacity
(rounded down, minimum 1, maximum 512). After an empty window it sleeps until the
next entry or shutdown. On overflow new entries
are dropped. On normal shutdown the writer drains and flushes without an fsync.
`check` does not create files. `run` needs a writable file.
Under systemd, enable the sample's `LogsDirectory` and set `access_log` to
`/var/log/paced/access.jsonl`. Restart to reopen a rotated file.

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
Add `--http2` to check HTTP/2 frame rejections. With aioquic 1.9.3 installed, `--http3 --aioquic` also checks active QUIC connections and HTTP/3 errors. Add `--http3` for a build with HTTP/3. Add `--curl /path/to/curl` to verify negotiated HTTP/2
and, when selected, HTTP/3 with a curl build supporting those protocols.


## Package a local build

On Linux ARM64, Linux x86-64 or macOS, run `python3 scripts/package_paced.py /path/to/paced` in
the checkout that built the program. It stages the executable, checks its build information and
both sample configurations, inspects the dynamic libraries, then writes a tarball and SHA-256
sidecar to `build/distributions/`. Use `--notice PATH` for notices of extra linked libraries.
The archive includes the program, local static site, proxy configuration, bilingual manuals and
license texts. The systemd unit is for Linux. Use a matching OS, architecture and system runtime.
Check a Linux archive with `sha256sum -c FILE.tar.gz.sha256` from its directory or on macOS with
`shasum -a 256 -c FILE.tar.gz.sha256`.

To test an archive as the build workflow does, run
`sh scripts/check_paced_bundle.sh /path/to/paced build/distributions --crypto openssl --tls --http2 --http3`
from the checkout. Pass the expected provider and only the protocols built. For HTTP/1 alone, use
`--crypto none` after the output directory. The script verifies the checksum, extracts the archive
and runs the process tests against that copy. Manual runs of the build workflow retain these
archives as job artifacts.
