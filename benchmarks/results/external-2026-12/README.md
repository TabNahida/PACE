# External protocol comparisons, December 2026

[简体中文](README.zh.md) · [Performance report](../../../docs/performance/comparisons.md)

PACE was measured at `239493d2d55b4c371f6375069fcbe6373a55c34d`, which includes the
`e618836` QUIC pacing change. The benchmark executables use the PACE library at that revision.
The Linux host was a Debian 13 x86-64 guest with 16 vCPUs on an Intel Xeon E5-2683 v4. All traffic
used IPv4 loopback. The server CPU set was 4 for one worker and 4–7 for four workers.
Load generators used CPUs 8–15 for HTTP and CPU 8 for the sequential TLS and single-stream QUIC tests.
The NAS wrapper held its exclusive measurement lock for each campaign.

## Implementations

| Implementation | Version and source | Build |
|:--|:--|:--|
| PACE | `239493d2d55b4c371f6375069fcbe6373a55c34d` | xmake `releasedbg`, GCC 14, OpenSSL 3.5.7 crypto, epoll |
| nginx | 1.26.3, Debian `1.26.3-3+deb13u12` | Installed with HTTP/2 and HTTP/3, OpenSSL 3.5.9 at runtime |
| H2O | 2.3.0-DEV, `18a1f0f0d08eafc648af9373b088a364ed29e61b` | GCC 14, CMake Release, MRuby off, OpenSSL 3.5.9 |
| MsQuic | `v2.6.3`, `16ca4d8d785d34fb22285e7c652e477ac16475a5` | GCC 14, CMake Release, system OpenSSL 3.5.9, SecNetPerf |
| ngtcp2 | `v1.26.0`, `6a22a4d7a111f6b52391910e40ad3681a09cfb9c` | GCC 14, CMake Release, OpenSSL helper built. Sample endpoints need libev development files and nghttp3 ≥1.18.0 development files. |
| quiche | `0.30.1`, `7ccccc7b7f4bd4ec6bc70219fdbe491024f5cb0b` | Source fetched. The host lacked Cargo and rustc. |
| OpenSSL | `s_server` 3.5.9, Debian `3.5.9-1~deb13u1` | System binary and shared libraries |

H2O stopped tagging releases in 2019 and directs users to track its current branch.
This record fixes the upstream commit that was current at checkout. [H2O release policy](https://github.com/h2o/h2o/releases/tag/tag-no-more-releases)

## Measurement

Each case rotates peer order and runs five trials. Cases with overlapping throughput ranges or
medians within 5% use nine trials. Individual case reruns also use nine. Summaries give the median, minimum and maximum for each metric.
Each percentile describes a single trial's completed requests, and the report takes the median of those
percentiles across trials. Trial logs include commands, configuration and tool output.

- HTTP servers return identical 64-byte and 4,096-byte bodies. PACE constructs buffered responses
  through its public protocol handlers. nginx and H2O use warmed static files. nginx enables
  `sendfile`, `tcp_nodelay` and a cache of open file descriptors. Four-worker TCP tests use
  `SO_REUSEPORT` for all three. Three verified requests establish readiness and warm the page cache
  before each measurement. [nginx directives](https://nginx.org/en/docs/http/ngx_http_core_module.html) · [H2O directives](https://h2o.examp1e.net/configure/base_directives.html)
- TCP HTTP trials use four load-generator threads with 32 persistent connections for one server
  worker and 64 for four. wrk 4.1.0 drives HTTP/1.1 and h2load 1.64.0 drives HTTP/2 with up to
  eight active streams per connection. Cleartext HTTP/2 uses prior knowledge. The timed load
  lasts two seconds. Secure cases use the same P-256 certificate, TLS 1.3, X25519 and
  AES-128-GCM. Server CPU is the sum of user and system time for the server process group,
  measured in Linux clock ticks from before client launch to its exit and divided by completed
  requests. It includes connection setup and client teardown. The h2load latency files are count
  histograms preserving every recorded latency at one-microsecond resolution.
- HTTP/3 uses one worker and a common PACE client because the installed h2load lacks `--h3`.
  Four client threads share eight persistent connections with eight outstanding request loops each.
  nginx and H2O enable UDP segmentation offload. PACE uses its default UDP batch and offload path.
  The timed window lasts two seconds and includes client and connection startup. The client
  validates every completed response and counts those completed within the window.
  [nginx QUIC configuration](https://nginx.org/en/docs/quic.html) · [H2O HTTP/3 directives](https://h2o.examp1e.net/configure/http3_directives.html)
- QUIC uses one connection and one active bidirectional stream. Both servers use CUBIC, with
  4 MiB initial connection credit and 256 KiB initial stream credit. Each transport retains its
  receive-window update policy. SecNetPerf compares a 64 MiB download after an eight-byte request
  and repeated 64-byte requests with 64-byte replies on fresh streams of the same established
  connection. The benchmark shares SecNetPerf's client across both servers and uses its native
  sample server for MsQuic. PACE implements the same framing over a native QUIC stream.
  MsQuic uses its epoll datapath and disables ECN for this run. The
  sample patch supplies the same certificate as PACE, matches the window settings and removes
  unused listeners. [SecNetPerf](https://github.com/microsoft/msquic/tree/v2.6.3/src/perf)
- TLS uses a common libssl client on sequential TCP connections. The client verifies the
  certificate and host, the negotiated version, group, cipher and expected session reuse.
  TLS 1.3 uses AES-128-GCM with either X25519 or P-256 and either P-256 ECDSA or RSA-2048.
  TLS 1.2 uses the matching ECDHE AES-128-GCM suite with full handshakes. For TLS 1.2 X25519
  with ECDSA, the client also advertises P-256 for the signing certificate and verifies that
  the selected key exchange is X25519. The full tests disable tickets and the resumed cases
  use one per connection, including the untimed seed handshake. Each trial times TCP socket creation,
  connection setup and `SSL_connect` over 800 connections. The rate divides the number of
  completions by the sum of their timed intervals. Ticket processing during shutdown and
  `close_notify` are outside that interval. [OpenSSL server options](https://docs.openssl.org/3.5/man1/openssl-s_server/)

## Reproduce

Use GCC 14, CMake, Ninja, xmake, Python 3.11 or newer, curl, OpenSSL 3.5, wrk, h2load and an
nginx with HTTP/2 and HTTP/3. From the controller, sync a worktree with the benchmark drivers
and the recorded PACE library source to a fresh NAS directory. The source builds and xmake
state stay in that directory.

```sh
nas.sh sync "$PWD" external-repeat
nas.sh build external-repeat 'sh benchmarks/results/external-2026-12/build.sh'
nas.sh bench external-repeat '
  status=0
  driver=benchmarks/results/external-2026-12/run.py
  rev=239493d2d55b4c371f6375069fcbe6373a55c34d
  for suite in http h3 quic; do
    python3 "$driver" "$suite" "build/results/$suite" --commit "$rev" || status=1
  done
  python3 "$driver" tls build/results/tls --handshakes 800 --commit "$rev" || status=1
  exit "$status"
'
nas.sh fetch external-repeat/build/results "$PWD/build/external-repeat"
```

Pass `--case` to select one case and override the CPU sets with `--server-cpus`,
`--single-cpu`, `--client-cpus` and `--latency-cpu`. The driver records the PACE revision
supplied by `--commit` and the executable hashes. Use a fresh output directory for each run.
For an instrumented repeat, pass `--profile pace --case h3-1-4096 --seconds 4` to the HTTP/3 suite.

## Raw records

The per-suite directories contain a machine and tool manifest, a complete trial ledger and a
summary in CSV and JSON with median and range. Each case directory contains the client output, server output
when present, the pinned commands, and the nginx and H2O configuration templates. In those
templates and commands, `$RUN` names the temporary fixture directory. Certificates and keys
are generated for each campaign using the manifest's commands.

The HTTP/3 campaign had one H2O validation request time out before the ninth 4 KiB measurement.
The original campaign is preserved. A fresh nine-trial 4 KiB series with curl retries during
validation supplies the published numbers for all three servers. The 64-byte numbers come
from the original campaign. Separate `perf` runs record self samples from PACE using the
`cpu-clock` event at 99 Hz.

[Build record](raw/builds.txt) · [TCP HTTP](raw/http/trials.jsonl) · [Initial HTTP/3](raw/h3/trials.jsonl) ·
[HTTP/3 rerun](raw/h3-retry/trials.jsonl) · [QUIC](raw/quic/trials.jsonl) · [TLS](raw/tls/trials.jsonl) ·
[Profiles](raw/profiles/)
