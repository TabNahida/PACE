# External protocol comparisons

[简体中文](comparisons.zh.md) · [Performance](README.md)

PACE, nginx, H2O, ngtcp2, MsQuic, quiche and OpenSSL ran on the same Linux x86-64 host. The tables give the rerun
of 5 December 2026 with PACE main at `852c61d9`, after 1.0.0-rc.1 and the HTTP/1 per-request fix, built and driven
exactly as in the earlier campaign of December 2026. The last column of each table repeats PACE's median from that
earlier campaign, which measured PACE at `239493d` for TCP HTTP and TLS and at `7952b3b` for QUIC and HTTP/3; the
peers' versions did not change. All tests used IPv4 loopback with disjoint server and load-generator CPU sets.
Figures show medians with observed minimum–maximum ranges from five or nine rotated trials.
[1.0 rerun](../../benchmarks/results/external-1.0-2026-12/README.md) · [Earlier campaign, with build flags, pinned commands and replay scripts](../../benchmarks/results/external-2026-12/README.md)

## HTTP/1.1 and HTTP/2

The TCP workloads serve either 64 bytes or 4 KiB on persistent connections. HTTP/1.1 uses wrk.
HTTP/2 uses h2load with eight streams per connection. Both use one and four server workers
and run across plaintext and TLS 1.3.

PACE served more requests per second than nginx in all sixteen cases and more than H2O in all four plaintext
HTTP/1.1 cases. With four workers and 64-byte plaintext HTTP/1.1 replies, PACE served 278.9 thousand
requests/s, followed by H2O at 246.0 thousand and nginx at 219.5 thousand. Server CPU per request was 14.1, 16.1
and 18.1 µs, respectively. H2O led every TLS and HTTP/2 case. With one worker and 4 KiB HTTP/2 over TLS, it served
131.9 thousand requests/s; PACE delivered 57.8 thousand and used 17.3 µs of server CPU per request, compared with
H2O's 7.6 µs. In the earlier campaign's profile, one AES-GCM routine accounted for 8.4% of PACE HTTP/2 TLS self
samples. [HTTP/2 profile](../../benchmarks/results/external-2026-12/raw/profiles/h2/h2-tls-1-4096/1-pace.perf-report)

Against the earlier campaign, PACE's HTTP/2 rates moved by −4% to +1%. Its HTTP/1.1 medians were 4–13% lower,
with trial ranges that overlap the earlier ones in every case; nginx moved by −7% to +9% on the same cases.

Rates are in thousands of requests/s. The CSV summaries include p50, p95, p99 and server CPU per request, each with its range.

| Protocol | Workers | Body (bytes) | Trials | PACE | nginx | H2O | PACE, earlier run |
|:--|--:|--:|--:|--:|--:|--:|--:|
| HTTP/1.1 | 1 | 64 | 5 | 77.1 [62.0–81.3] | 50.6 [48.5–52.3] | 55.9 [54.0–58.1] | 81.5 |
| HTTP/1.1 | 1 | 4,096 | 9 | 60.6 [54.5–65.1] | 47.1 [41.8–48.4] | 55.5 [53.9–56.8] | 63.4 |
| HTTP/1.1 | 4 | 64 | 5 | 278.9 [268.5–306.5] | 219.5 [197.6–224.6] | 246.0 [231.9–255.3] | 319.3 |
| HTTP/1.1 | 4 | 4,096 | 9 | 257.5 [235.9–273.7] | 212.4 [191.4–220.0] | 241.5 [229.1–243.8] | 269.3 |
| HTTP/1.1 TLS | 1 | 64 | 5 | 42.6 [41.4–45.1] | 32.0 [30.8–32.3] | 60.3 [54.1–61.1] | 45.3 |
| HTTP/1.1 TLS | 1 | 4,096 | 5 | 32.9 [31.2–35.7] | 28.7 [26.5–29.7] | 49.4 [47.4–51.3] | 36.1 |
| HTTP/1.1 TLS | 4 | 64 | 9 | 193.5 [176.9–220.9] | 139.2 [123.9–155.8] | 204.2 [188.9–215.5] | 209.8 |
| HTTP/1.1 TLS | 4 | 4,096 | 9 | 154.2 [141.3–163.8] | 124.7 [114.4–130.1] | 183.1 [145.2–188.0] | 162.4 |
| HTTP/2 | 1 | 64 | 5 | 168.1 [165.4–175.6] | 43.8 [43.6–45.1] | 269.6 [256.0–277.3] | 166.5 |
| HTTP/2 | 1 | 4,096 | 5 | 127.8 [123.7–135.6] | 39.3 [37.5–42.6] | 194.9 [184.0–198.9] | 131.6 |
| HTTP/2 | 4 | 64 | 5 | 650.2 [642.1–652.3] | 196.0 [186.3–201.6] | 701.3 [658.0–724.5] | 661.4 |
| HTTP/2 | 4 | 4,096 | 5 | 512.0 [484.1–516.5] | 187.2 [171.8–194.2] | 608.5 [562.5–612.1] | 520.5 |
| HTTP/2 TLS | 1 | 64 | 5 | 126.9 [123.4–128.3] | 43.9 [41.4–49.0] | 232.1 [223.7–235.2] | 132.4 |
| HTTP/2 TLS | 1 | 4,096 | 5 | 57.8 [55.4–59.0] | 37.9 [35.8–41.2] | 131.9 [124.8–133.1] | 58.6 |
| HTTP/2 TLS | 4 | 64 | 5 | 521.9 [502.6–531.1] | 195.7 [174.5–225.1] | 567.4 [540.8–582.5] | 544.1 |
| HTTP/2 TLS | 4 | 4,096 | 5 | 245.4 [197.5–251.2] | 169.9 [135.4–170.4] | 391.4 [387.6–394.8] | 249.8 |

[HTTP/1.1 and HTTP/2 request rates, latency and CPU ranges](../../benchmarks/results/external-1.0-2026-12/raw/http/summary.csv)

## HTTP/3

PACE, nginx, H2O, ngtcp2 and quiche each run on one server CPU. All use the same PACE client
because the installed h2load lacks HTTP/3 support. The client uses eight connections and runs
eight request loops on each connection. The ngtcp2 and quiche sample servers serve the same
static files as nginx and H2O. The quiche sample reads the file into a buffer for each request.

For 4 KiB replies, PACE used 43.8 µs of server CPU per request and the other servers used
14.7–55.9 µs. In the earlier campaign's PACE profile, a kernel spin unlock routine accounted
for 9.6% of self samples. AES-GCM and QUIC packet construction also appeared among the leading symbols.

Rates are in thousands of requests/s. Every server completed all timed trials.

| Body (bytes) | Trials | PACE | nginx | H2O | ngtcp2 | quiche | PACE, earlier run |
|--:|--:|--:|--:|--:|--:|--:|--:|
| 64 | 5 | 68.7 [68.1–69.6] | 76.8 [76.4–78.6] | 138.7 [120.2–141.6] | 55.9 [51.7–56.6] | 28.3 [25.3–28.7] | 70.1 |
| 4,096 | 5 | 22.7 [19.5–22.9] | 59.9 [58.6–61.3] | 67.4 [65.2–68.3] | 41.1 [39.2–42.1] | 17.9 [16.8–18.5] | 22.4 |

[HTTP/3 summary](../../benchmarks/results/external-1.0-2026-12/raw/h3/summary.csv) · [Earlier HTTP/3 profile](../../benchmarks/results/external-2026-12/raw/profiles-rerun/h3/h3-1-4096/1-pace.perf-report)

### HTTP/3 follow-up against v0.6.1

On the same host and 4 KiB workload, the native parent served 22.53 thousand requests/s,
v0.6.1 with nghttp3 and ngtcp2 served 22.41 thousand, and nginx served 59.35 thousand.
The native parent and v0.6.1 were within 0.4% on the median paired trial. With the same
client advertising a 1,472-byte UDP payload ceiling, nginx reached 53.50 thousand requests/s
and used GSO for 96% of its sent datagrams, compared with 13.5% for native PACE at the
same maximum size. The combined receive changes reached 23.13 thousand requests/s,
up 3.4% over the parent and 4.8% over v0.6.1 on the median paired trial. nginx reached
60.45 thousand in that final campaign. Sending UDP through the kernel remains the
largest cost in the native profile.
[Release comparison, UDP counts and CPU profiles](../../benchmarks/results/http3-server-2026-12/README.md)

## QUIC transport

MsQuic's SecNetPerf client drives all four servers. It measures a 64 MiB download and
64-byte request/reply latency on one established QUIC connection. The servers use CUBIC,
a 4 MiB initial connection window and a 256 KiB initial stream window. The ngtcp2 and quiche
transport servers adapt their sample apps to SecNetPerf framing. The comparison uses
quiche 0.28.0, which builds with the host's Rust 1.85.1. quiche 0.29.0 raised the minimum to 1.88.
[quiche 0.28.0 manifest](https://github.com/cloudflare/quiche/blob/0.28.0/quiche/Cargo.toml) · [quiche 0.29.0 release notes](https://github.com/cloudflare/quiche/releases/tag/0.29.0)

Median p50 latencies for short exchanges ranged from 93 to 114 µs across the four servers.
In the earlier campaign's PACE bulk profile, an AES-GCM routine accounted for 6.7% of self
samples and the QUIC packet construction routine accounted for 4.4%. Kernel UDP enqueue was
also among the leading symbols.
[QUIC bulk profile](../../benchmarks/results/external-2026-12/raw/profiles-rerun/quic/bulk/1-pace.perf-report)

| Workload | Trials | PACE | ngtcp2 | MsQuic | quiche | PACE, earlier run |
|:--|--:|--:|--:|--:|--:|--:|
| 64 MiB download (MiB/s) | 5 | 219.4 [214.4–249.4] | 480.8 [444.6–489.2] | 672.1 [629.1–684.8] | 328.5 [299.9–357.0] | 231.8 |
| 64-byte request/reply (req/s) | 9 | 8,538 [8,262–8,770] | 7,935 [7,812–8,317] | 8,929 [8,465–9,018] | 10,131 [10,022–10,502] | 8,788 |
| 64-byte request/reply p50 (µs) | 9 | 110 [107–114] | 114 [111–119] | 106 [104–111] | 93 [89–94] | 106 |
| 64-byte request/reply p99 (µs) | 9 | 150 [147–155] | 158 [153–164] | 145 [141–153] | 130 [127–132] | 153 |

[QUIC summary](../../benchmarks/results/external-1.0-2026-12/raw/quic/summary.csv)

## TLS handshakes

The same libssl client drives full and resumed TLS 1.3 handshakes and full TLS 1.2
handshakes, with P-256 ECDSA and RSA-2048 certificates and X25519 and P-256 key exchange.

In the earlier campaign, four field-arithmetic routines accounted for about 35% of PACE self samples in the
TLS 1.3 X25519 ECDSA resumed case.
[Resumed TLS profile](../../benchmarks/results/external-2026-12/raw/profiles/tls/13-X25519-ecdsa-resumed/1-pace.perf-report)

Handshakes per second. PACE was within 5% of OpenSSL with P-256 and trailed it by 8%–20% with X25519.

| Version | Group | Certificate | Handshake | Trials | PACE | OpenSSL | PACE, earlier run |
|:--|:--|:--|:--|--:|--:|--:|--:|
| 1.3 | X25519 | ECDSA | Full | 5 | 807 [804–816] | 932 [924–935] | 808 |
| 1.3 | X25519 | ECDSA | Resumed | 5 | 1,069 [1,065–1,071] | 1,314 [1,292–1,327] | 1,081 |
| 1.3 | X25519 | RSA | Full | 5 | 527 [515–528] | 575 [571–577] | 525 |
| 1.3 | X25519 | RSA | Resumed | 5 | 1,057 [1,055–1,059] | 1,327 [1,280–1,345] | 1,074 |
| 1.3 | P-256 | ECDSA | Full | 9 | 861 [857–873] | 860 [853–870] | 870 |
| 1.3 | P-256 | ECDSA | Resumed | 9 | 1,135 [1,119–1,167] | 1,190 [1,138–1,208] | 1,163 |
| 1.3 | P-256 | RSA | Full | 9 | 532 [527–542] | 548 [536–553] | 538 |
| 1.3 | P-256 | RSA | Resumed | 9 | 1,156 [1,130–1,171] | 1,205 [1,189–1,214] | 1,161 |
| 1.2 | X25519 | ECDSA | Full | 5 | 829 [819–830] | 969 [955–976] | 824 |
| 1.2 | X25519 | RSA | Full | 5 | 524 [522–525] | 588 [576–590] | 519 |
| 1.2 | P-256 | ECDSA | Full | 9 | 893 [874–903] | 896 [888–909] | 891 |
| 1.2 | P-256 | RSA | Full | 5 | 528 [528–530] | 556 [552–558] | 533 |

[TLS summary](../../benchmarks/results/external-1.0-2026-12/raw/tls/summary.csv)

## HTTP gateway

The gateway runner drives PACE's gateway on its epoll and io_uring backends and nginx with the same load
generator; it is described in [HTTP gateway](http-gateway.md). Rates are in thousands of requests/s, five trials
each.

| Scenario | Workers | PACE epoll | PACE io_uring | nginx |
|:--|--:|--:|--:|--:|
| Static files | 1 | 26.3 [24.5–27.9] | 39.3 [38.6–40.0] | 34.7 [32.7–35.2] |
| Static files | 4 | 76.8 [73.5–89.0] | 79.7 [73.0–84.8] | 72.6 [64.2–74.0] |
| Static files, cached | 1 | 55.0 [51.9–63.4] | 68.4 [67.6–72.1] | 51.5 [47.7–55.7] |
| Static files, cached | 4 | 85.8 [83.3–86.9] | 80.0 [77.6–83.0] | 74.7 [72.0–75.7] |
| Reverse proxy | 1 | 18.1 [17.6–19.1] | 27.1 [25.5–27.8] | 30.4 [30.0–31.8] |
| Reverse proxy | 4 | 57.3 [31.3–64.8] | 65.2 [56.3–79.0] | 85.9 [57.9–90.8] |
| Reverse proxy, cached | 1 | 53.2 [47.6–54.7] | 69.2 [67.2–70.3] | 26.6 [24.5–28.2] |
| Reverse proxy, cached | 4 | 87.9 [86.0–88.3] | 82.2 [81.2–82.2] | 71.5 [63.5–75.0] |

[Gateway trials and summaries](../../benchmarks/results/external-1.0-2026-12/raw/gateway.json)
