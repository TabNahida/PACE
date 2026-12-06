# External protocol comparisons

[简体中文](comparisons.zh.md) · [Performance](README.md)

On 6 December 2026, we measured PACE `72dee849` with the peer binaries from the 1.0 rerun on the same Debian 13
guest (Intel Xeon E5-2683 v4, 16 vCPUs). Each table gives medians with observed minimum–maximum ranges.
The last column gives PACE's median from the 1.0 rerun at `852c61d9` on 5 December. The protocol suites used IPv4
loopback and disjoint server and load-generator CPU sets, rotating peers for five or nine trials per case. The
gateway used the same load generator for each frontend and ran unpinned.

[Campaign record and raw trials](../../benchmarks/results/external-perf-2026-12/README.md) · [1.0 rerun](../../benchmarks/results/external-1.0-2026-12/README.md) · [Peer builds and replay commands](../../benchmarks/results/external-2026-12/README.md)

## HTTP/1.1 and HTTP/2

The TCP workloads serve either 64 bytes or 4 KiB on persistent connections. HTTP/1.1 uses wrk.
HTTP/2 uses h2load with eight streams per connection. Both use one and four server workers
and run across plaintext and TLS 1.3.

PACE had the highest median request rate in 15 of the 16 cases, including all four 4 KiB cases with four
workers. With one worker and 4 KiB over HTTP/2 TLS, H2O led PACE by about 0.2% (127,572 versus 127,316 req/s).
Their trial ranges overlap. Rates below are in thousands of requests/s. The CSV also gives p50, p95, p99 and server
CPU time per request.

| Protocol | Workers | Body (bytes) | Trials | PACE | nginx | H2O | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|--:|
| HTTP/1.1 | 1 | 64 | 5 | 89.4 [70.5–94.7] | 48.0 [46.2–49.0] | 54.5 [50.8–56.0] | 77.1 |
| HTTP/1.1 | 1 | 4,096 | 5 | 64.2 [61.0–76.2] | 44.8 [43.2–46.5] | 52.2 [47.6–54.5] | 60.6 |
| HTTP/1.1 | 4 | 64 | 5 | 376.8 [352.3–383.2] | 207.1 [206.5–214.3] | 239.1 [217.5–244.0] | 278.9 |
| HTTP/1.1 | 4 | 4,096 | 9 | 319.5 [228.3–334.3] | 201.6 [174.1–208.9] | 231.4 [215.3–240.4] | 257.5 |
| HTTP/1.1 TLS | 1 | 64 | 5 | 69.7 [64.9–72.4] | 29.1 [27.2–35.1] | 61.2 [57.2–64.8] | 42.6 |
| HTTP/1.1 TLS | 1 | 4,096 | 5 | 53.1 [50.6–57.1] | 25.8 [24.5–27.7] | 46.7 [44.5–49.3] | 32.9 |
| HTTP/1.1 TLS | 4 | 64 | 5 | 263.7 [241.6–274.6] | 132.4 [129.2–150.5] | 208.2 [200.6–209.8] | 193.5 |
| HTTP/1.1 TLS | 4 | 4,096 | 5 | 220.5 [214.1–231.6] | 119.0 [105.6–123.7] | 181.1 [180.5–188.4] | 154.2 |
| HTTP/2 | 1 | 64 | 5 | 291.2 [279.8–294.1] | 43.3 [41.3–44.3] | 264.2 [260.3–265.9] | 168.1 |
| HTTP/2 | 1 | 4,096 | 5 | 194.5 [193.5–200.5] | 38.4 [35.5–41.6] | 184.3 [177.6–192.9] | 127.8 |
| HTTP/2 | 4 | 64 | 9 | 739.6 [664.8–762.1] | 198.4 [176.7–199.9] | 688.3 [649.2–718.3] | 650.2 |
| HTTP/2 | 4 | 4,096 | 5 | 641.5 [618.6–648.0] | 190.2 [179.6–194.5] | 605.2 [578.5–618.0] | 512.0 |
| HTTP/2 TLS | 1 | 64 | 5 | 254.1 [231.8–256.2] | 44.8 [40.6–46.8] | 211.5 [205.2–224.6] | 126.9 |
| HTTP/2 TLS | 1 | 4,096 | 9 | 127.3 [123.9–130.3] | 35.0 [31.0–38.5] | 127.6 [116.5–130.5] | 57.8 |
| HTTP/2 TLS | 4 | 64 | 5 | 613.0 [581.9–626.0] | 202.0 [193.5–209.1] | 542.6 [521.8–576.4] | 521.9 |
| HTTP/2 TLS | 4 | 4,096 | 5 | 419.5 [409.7–431.7] | 155.2 [142.7–175.5] | 395.3 [377.6–406.3] | 245.4 |

[Raw summary](../../benchmarks/results/external-perf-2026-12/raw/http/summary.csv)

## HTTP/3

PACE, nginx, H2O, ngtcp2 and quiche each run on one server CPU. All use the same PACE client
because the installed h2load lacks HTTP/3 support. The client uses eight connections and runs
eight request loops on each connection. The ngtcp2 and quiche sample servers serve the same
static files as nginx and H2O. The quiche sample reads the file into a buffer for each request.

With 64-byte bodies, H2O led PACE by about 1% (135.5 versus 134.0 thousand requests/s), with overlapping ranges. H2O completed eight of nine trials because the curl readiness probe timed out in trial 6
(exit 28). Every other trial completed. With 4 KiB bodies, PACE rose from 22.7 to 86.4 thousand requests/s
and led all four peers. Rates below are in thousands of requests/s.

| Body (bytes) | Trials | PACE | nginx | H2O | ngtcp2 | quiche | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|--:|
| 64 | 9 (H2O 8) | 134.0 [123.6–137.4] | 76.6 [69.2–82.1] | 135.5 [133.9–138.0] | 59.3 [53.5–60.9] | 24.5 [21.6–26.6] | 68.7 |
| 4,096 | 9 | 86.4 [77.6–91.4] | 56.1 [51.7–58.3] | 57.8 [54.8–59.2] | 39.1 [36.3–40.8] | 16.9 [16.1–19.1] | 22.7 |

[Raw summary](../../benchmarks/results/external-perf-2026-12/raw/h3/summary.csv)

## QUIC transport

MsQuic's SecNetPerf client drives all four servers. It measures a 64 MiB download and
64-byte request/reply latency on one established QUIC connection. The servers use CUBIC,
a 4 MiB initial connection window and a 256 KiB initial stream window. The ngtcp2 and quiche
transport servers adapt their sample apps to SecNetPerf framing. The comparison uses
quiche 0.28.0, which builds with the host's Rust 1.85.1. quiche 0.29.0 raised the minimum to 1.88.
[quiche 0.28.0 manifest](https://github.com/cloudflare/quiche/blob/0.28.0/quiche/Cargo.toml) · [quiche 0.29.0 release notes](https://github.com/cloudflare/quiche/releases/tag/0.29.0)

MsQuic led the download at 670.2 MiB/s, followed by PACE at 541.0 MiB/s. quiche led request/reply
at 10,476 req/s and had the lowest p50 (89 µs). PACE served 10,315 req/s and had the lowest median p99
(128 µs versus 130 µs for quiche). Their request-rate and latency ranges overlap.

| Workload | Trials | PACE | ngtcp2 | MsQuic | quiche | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|
| 64 MiB download (MiB/s) | 5 | 541.0 [517.6–544.1] | 482.3 [473.0–492.7] | 670.2 [654.1–675.9] | 331.6 [305.5–339.6] | 219.4 |
| 64-byte request/reply (req/s) | 9 | 10,315 [9,926–10,492] | 8,212 [7,885–8,291] | 8,811 [8,636–9,240] | 10,476 [10,118–10,828] | 8,538 |
| 64-byte request/reply p50 (µs) | 9 | 92 [89–95] | 115 [112–117] | 106 [103–110] | 89 [87–94] | 110 |
| 64-byte request/reply p99 (µs) | 9 | 128 [125–137] | 161 [154–166] | 148 [142–154] | 130 [123–133] | 150 |

[Raw summary](../../benchmarks/results/external-perf-2026-12/raw/quic/summary.csv)

## TLS handshakes

The same libssl client drives full and resumed TLS 1.3 handshakes and full TLS 1.2
handshakes, with P-256 ECDSA and RSA-2048 certificates and X25519 and P-256 key exchange.

PACE completed more handshakes/s than OpenSSL in all twelve cases. In TLS 1.3 with X25519 and ECDSA,
PACE completed 1,081 full and 1,513 resumed handshakes/s, compared with OpenSSL's 932 and 1,317.

| Version | Group | Certificate | Handshake | Trials | PACE | OpenSSL | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|--:|
| 1.3 | X25519 | ECDSA | Full | 5 | 1,081 [1,052–1,082] | 932 [923–940] | 807 |
| 1.3 | X25519 | ECDSA | Resumed | 5 | 1,513 [1,491–1,523] | 1,317 [1,286–1,328] | 1,069 |
| 1.3 | X25519 | RSA | Full | 5 | 620 [610–624] | 582 [569–586] | 527 |
| 1.3 | X25519 | RSA | Resumed | 5 | 1,510 [1,490–1,523] | 1,348 [1,337–1,355] | 1,057 |
| 1.3 | P-256 | ECDSA | Full | 5 | 975 [962–978] | 856 [852–868] | 861 |
| 1.3 | P-256 | ECDSA | Resumed | 5 | 1,321 [1,307–1,334] | 1,190 [1,153–1,199] | 1,135 |
| 1.3 | P-256 | RSA | Full | 5 | 590 [586–593] | 552 [541–570] | 532 |
| 1.3 | P-256 | RSA | Resumed | 5 | 1,335 [1,316–1,351] | 1,210 [1,175–1,218] | 1,156 |
| 1.2 | X25519 | ECDSA | Full | 5 | 1,073 [1,053–1,091] | 982 [952–999] | 829 |
| 1.2 | X25519 | RSA | Full | 5 | 626 [620–639] | 585 [573–603] | 524 |
| 1.2 | P-256 | ECDSA | Full | 5 | 993 [982–1,011] | 909 [884–917] | 893 |
| 1.2 | P-256 | RSA | Full | 9 | 587 [577–589] | 557 [549–562] | 528 |

[Raw summary](../../benchmarks/results/external-perf-2026-12/raw/tls/summary.csv)

## HTTP gateway

The same load generator drives PACE on epoll and io_uring and nginx. Each case ran five times. Rates are in
thousands of requests/s. [Gateway method](http-gateway.md)

One io_uring worker served 92.2 thousand cached proxy requests/s and 47.9 thousand uncached, compared with
25.7 and 30.7 thousand for nginx. With four workers the uncached proxy medians were within 1% on both PACE
backends and nginx, with overlapping ranges.

| Scenario | Workers | PACE epoll | PACE io_uring | nginx | PACE 852c61d9 (epoll / io_uring) |
|:--|--:|--:|--:|--:|--:|
| Static files | 1 | 33.5 [32.6–34.2] | 58.6 [55.9–59.5] | 32.9 [30.2–34.0] | 26.3 / 39.3 |
| Static files | 4 | 87.7 [81.4–89.6] | 88.7 [87.7–90.3] | 72.2 [70.1–74.5] | 76.8 / 79.7 |
| Static files, cached | 1 | 70.0 [64.2–73.5] | 94.3 [89.2–96.6] | 50.4 [47.5–56.0] | 55.0 / 68.4 |
| Static files, cached | 4 | 86.6 [83.4–87.1] | 84.6 [83.9–87.6] | 72.6 [71.7–74.3] | 85.8 / 80.0 |
| Reverse proxy | 1 | 37.1 [36.1–38.4] | 47.9 [46.6–49.1] | 30.7 [29.5–32.7] | 18.1 / 27.1 |
| Reverse proxy | 4 | 92.8 [80.4–95.7] | 93.4 [91.4–96.4] | 92.6 [69.3–94.0] | 57.3 / 65.2 |
| Reverse proxy, cached | 1 | 69.2 [62.5–73.3] | 92.2 [88.7–95.1] | 25.7 [24.5–27.2] | 53.2 / 69.2 |
| Reverse proxy, cached | 4 | 88.0 [86.4–88.3] | 86.9 [86.1–88.7] | 69.4 [66.9–72.3] | 87.9 / 82.2 |

[Raw summary](../../benchmarks/results/external-perf-2026-12/raw/gateway.json)

## TCP echo

The separate Linux epoll run at `8dcf70cc` measured PACE at 106,157 req/s, Asio at 101,156 and libuv at
91,806. PACE had the lowest p99 and libuv the lowest p50. The TCP report gives all five trials' ranges and the
corresponding macOS comparison. [TCP echo](tcp.md)
