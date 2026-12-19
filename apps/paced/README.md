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
  defaults to 64 (1–1000000). Idle capacity is the smaller of that limit and 16.
  `timeout_ms` defaults to 30000 (1–86400000) for buffered exchanges or streamed response
  headers. Response caching is off.
- Each `[[site.files]]` needs a `prefix` and `directory`. Publish only small public files.
  Reads are synchronous with an 8 MiB default limit per file. Relative paths start at the
  directory containing the configuration.
- Enable `--dns=y` for hostname origins, `--tls=y` for HTTPS and `--http2=y` for HTTP/2.
  To serve HTTPS, add `[tls]` before the first site. Set `certificate` and `key` to the PEM
  chain and unencrypted private key paths. Override both for a site in `[site.tls]`.
  Without a top-level TLS table the listener serves cleartext HTTP.

## Validation and shutdown

`check` validates configuration, directories, certificates and compiled features without binding
a port or contacting upstreams. Unknown fields, duplicate hosts and invalid settings fail with
a nonzero exit code. `run` also detects bind errors. On POSIX, SIGHUP reloads certificates only,
retaining the previous set on failure. Restart after editing TOML. SIGTERM or Ctrl+C drains
in-flight requests for up to 30 seconds by default.

Run `python3 tests/gateway/paced.py /path/to/paced` for a minimal build. Append `--tls` for a
TLS build and use Python linked with OpenSSL. The macOS system LibreSSL 2.8.3 client failed
PACE's TLS 1.2 EMS and secure renegotiation checks in local testing.
