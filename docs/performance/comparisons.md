# External protocol comparisons

[简体中文](comparisons.zh.md) · [Performance](README.md)

PACE, nginx, H2O, ngtcp2, MsQuic, quiche and OpenSSL ran on the same Linux x86-64 host in December 2026.
All tests used IPv4 loopback with disjoint server and load-generator CPU sets. PACE ran at
`7952b3b` for the QUIC and HTTP/3 reruns and at `239493d` for TCP HTTP and TLS. Figures show
medians with observed minimum–maximum ranges from five or nine rotated trials. The complete
record includes build flags, pinned commands, raw output and replay scripts.
[Benchmark record](../../benchmarks/results/external-2026-12/README.md)

## HTTP/1.1 and HTTP/2

The TCP workloads serve either 64 bytes or 4 KiB on persistent connections. HTTP/1.1 uses wrk.
HTTP/2 uses h2load with eight streams per connection. Both use one and four server workers
and run across plaintext and TLS 1.3.

With four workers and 64-byte plaintext HTTP/1.1 replies, PACE served 319.3 thousand
requests/s, followed by H2O at 240.3 thousand and nginx at 203.7 thousand. Server CPU
per request was 12.4, 16.4 and 19.3 µs, respectively. With one worker and 4 KiB HTTP/2
over TLS, H2O led at 132.1 thousand requests/s. PACE delivered 58.6 thousand requests/s
and used 17.1 µs of server CPU per request, compared with H2O's 7.6 µs.
One AES-GCM routine accounted for 8.4% of PACE HTTP/2 TLS self samples.
[HTTP/2 profile](../../benchmarks/results/external-2026-12/raw/profiles/h2/h2-tls-1-4096/1-pace.perf-report)

Rates are in thousands of requests/s. The CSV summaries include p50, p95, p99 and server CPU per request, each with its range.

| Protocol | Workers | Body (bytes) | Trials | PACE | nginx | H2O |
|:--|--:|--:|--:|--:|--:|--:|
| HTTP/1.1 | 1 | 64 | 5 | 81.5 [74.9–87.7] | 46.4 [45.0–51.2] | 56.7 [55.5–57.9] |
| HTTP/1.1 | 1 | 4,096 | 5 | 63.4 [61.7–64.7] | 47.6 [44.6–49.4] | 53.5 [51.5–56.9] |
| HTTP/1.1 | 4 | 64 | 9 | 319.3 [240.1–330.7] | 203.7 [188.0–223.1] | 240.3 [226.7–245.7] |
| HTTP/1.1 | 4 | 4,096 | 9 | 269.3 [223.0–287.5] | 202.0 [180.5–213.6] | 232.9 [222.1–244.9] |
| HTTP/1.1 TLS | 1 | 64 | 5 | 45.3 [41.7–47.4] | 31.2 [25.9–32.8] | 59.4 [52.1–64.1] |
| HTTP/1.1 TLS | 1 | 4,096 | 5 | 36.1 [32.1–38.7] | 27.3 [24.4–27.8] | 48.7 [45.5–51.6] |
| HTTP/1.1 TLS | 4 | 64 | 9 | 209.8 [188.0–224.9] | 136.6 [126.1–160.8] | 204.6 [192.9–211.7] |
| HTTP/1.1 TLS | 4 | 4,096 | 9 | 162.4 [145.7–177.7] | 123.3 [110.8–134.1] | 178.4 [169.8–187.6] |
| HTTP/2 | 1 | 64 | 5 | 166.5 [163.2–178.3] | 45.3 [42.7–45.9] | 261.2 [242.0–274.8] |
| HTTP/2 | 1 | 4,096 | 5 | 131.6 [127.6–135.8] | 42.4 [38.0–43.1] | 196.0 [176.8–199.8] |
| HTTP/2 | 4 | 64 | 5 | 661.4 [639.7–667.9] | 198.3 [185.7–204.5] | 702.5 [690.8–708.5] |
| HTTP/2 | 4 | 4,096 | 5 | 520.5 [513.3–524.1] | 184.6 [172.9–193.3] | 602.9 [584.9–607.1] |
| HTTP/2 TLS | 1 | 64 | 5 | 132.4 [127.2–133.6] | 46.9 [40.9–48.4] | 218.6 [205.3–234.6] |
| HTTP/2 TLS | 1 | 4,096 | 5 | 58.6 [57.0–60.7] | 38.3 [37.5–41.3] | 132.1 [130.5–137.0] |
| HTTP/2 TLS | 4 | 64 | 9 | 544.1 [523.0–547.6] | 206.3 [174.0–213.2] | 567.8 [543.6–574.4] |
| HTTP/2 TLS | 4 | 4,096 | 5 | 249.8 [245.5–261.2] | 160.5 [143.2–175.8] | 391.7 [375.8–397.4] |

[HTTP/1.1 and HTTP/2 request rates, latency and CPU ranges](../../benchmarks/results/external-2026-12/raw/http/summary.csv)

## HTTP/3

PACE, nginx, H2O, ngtcp2 and quiche each run on one server CPU. All use the same PACE client
because the installed h2load lacks HTTP/3 support. The client uses eight connections and runs
eight request loops on each connection. The ngtcp2 and quiche sample servers serve the same
static files as nginx and H2O. The quiche sample reads the file into a buffer for each request.

For 4 KiB replies, PACE used 43.6 µs of server CPU per request and the other servers used
15.2–56.1 µs. In a separate PACE profile from the ngtcp2 comparison, a kernel
spin unlock routine accounted for 9.6% of self samples. AES-GCM and QUIC packet construction
also appeared among the leading symbols.

Rates are in thousands of requests/s. The 64-byte row uses the repeat rotation and the 4 KiB row
uses the first rotation. Every server completed all timed trials in the rotation used for its row.
Readiness probes timed out in different cases across the two runs.

| Body (bytes) | Trials | PACE | nginx | H2O | ngtcp2 | quiche |
|--:|--:|--:|--:|--:|--:|--:|
| 64 | 5 | 70.1 [69.2–70.6] | 78.8 [75.4–79.8] | 142.3 [140.0–143.1] | 53.9 [53.2–56.2] | 26.4 [25.7–28.2] |
| 4,096 | 9 | 22.9 [22.7–23.0] | 58.9 [56.2–61.7] | 65.0 [59.4–68.0] | 40.9 [38.1–42.2] | 17.8 [17.2–18.5] |

[64-byte rotation summary](../../benchmarks/results/external-2026-12/raw/h3-quiche-repeat/summary.csv) · [4 KiB rotation summary](../../benchmarks/results/external-2026-12/raw/h3-quiche-first/summary.csv) · [HTTP/3 profile](../../benchmarks/results/external-2026-12/raw/profiles-rerun/h3/h3-1-4096/1-pace.perf-report)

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

Median p50 latencies for short exchanges ranged from 89 to 111 µs across the four servers.
In the separate PACE bulk profile from the ngtcp2 comparison, an AES-GCM routine accounted
for 6.7% of self samples and the QUIC packet construction routine accounted for 4.4%.
Kernel UDP enqueue was also among the leading symbols.
[QUIC bulk profile](../../benchmarks/results/external-2026-12/raw/profiles-rerun/quic/bulk/1-pace.perf-report)

| Workload | Trials | PACE | ngtcp2 | MsQuic | quiche |
|:--|--:|--:|--:|--:|--:|
| 64 MiB download (MiB/s) | 5 | 231.8 [194.0–250.2] | 484.6 [465.0–491.5] | 668.4 [617.1–698.9] | 341.7 [319.4–343.5] |
| 64-byte request/reply (req/s) | 9 | 8,788 [8,656–8,990] | 8,321 [8,012–8,493] | 9,041 [8,810–9,421] | 10,529 [10,405–10,884] |
| 64-byte request/reply p50 (µs) | 9 | 106 [104–108] | 111 [109–114] | 103 [100–106] | 89 [86–89] |
| 64-byte request/reply p99 (µs) | 9 | 153 [147–157] | 163 [152–167] | 147 [144–155] | 128 [125–135] |

[QUIC summary](../../benchmarks/results/external-2026-12/raw/quic-quiche/summary.csv)

## TLS handshakes

The same libssl client drives full and resumed TLS 1.3 handshakes and full TLS 1.2
handshakes, with P-256 ECDSA and RSA-2048 certificates and X25519 and P-256 key exchange.

Four field-arithmetic routines accounted for about 35% of PACE self samples in the
TLS 1.3 X25519 ECDSA resumed case.
[Resumed TLS profile](../../benchmarks/results/external-2026-12/raw/profiles/tls/13-X25519-ecdsa-resumed/1-pace.perf-report)

Handshakes per second. PACE trailed OpenSSL by 0.4%–3.7% with P-256 and by 10%–21% with X25519.

| Version | Group | Certificate | Handshake | Trials | PACE | OpenSSL |
|:--|:--|:--|:--|--:|--:|--:|
| 1.3 | X25519 | ECDSA | Full | 5 | 808 [800–816] | 934 [924–947] |
| 1.3 | X25519 | ECDSA | Resumed | 5 | 1,081 [1,058–1,103] | 1,328 [1,307–1,352] |
| 1.3 | X25519 | RSA | Full | 5 | 525 [510–527] | 583 [579–590] |
| 1.3 | X25519 | RSA | Resumed | 5 | 1,074 [1,065–1,094] | 1,353 [1,334–1,385] |
| 1.3 | P-256 | ECDSA | Full | 9 | 870 [862–881] | 874 [855–897] |
| 1.3 | P-256 | ECDSA | Resumed | 9 | 1,163 [1,142–1,180] | 1,204 [1,159–1,221] |
| 1.3 | P-256 | RSA | Full | 9 | 538 [536–545] | 552 [548–557] |
| 1.3 | P-256 | RSA | Resumed | 9 | 1,161 [1,147–1,173] | 1,206 [1,193–1,216] |
| 1.2 | X25519 | ECDSA | Full | 5 | 824 [811–839] | 981 [958–997] |
| 1.2 | X25519 | RSA | Full | 5 | 519 [509–524] | 581 [567–589] |
| 1.2 | P-256 | ECDSA | Full | 9 | 891 [863–919] | 899 [866–927] |
| 1.2 | P-256 | RSA | Full | 9 | 533 [527–538] | 550 [537–562] |

[TLS summary](../../benchmarks/results/external-2026-12/raw/tls/summary.csv)
