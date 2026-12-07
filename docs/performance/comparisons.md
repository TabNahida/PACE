# External protocol comparisons

[简体中文](comparisons.zh.md) · [Performance](README.md)

On 7 December 2026, PACE `bb662d2a` and its peers ran on the same Debian 13 KVM guest (Intel Xeon E5-2683 v4, 16 vCPUs). Each implementation used the same IPv4 loopback workload, client and worker count for a case. Protocol and echo suites used disjoint server and client CPU sets. The gateway ran unpinned. Peers rotated for five trials, extending to nine for overlapping rate ranges or medians within 5%. Cells give the median [minimum–maximum], with the best unrounded median in bold. Latencies are medians of per-trial percentiles. Previous PACE medians are from 6 December. The TLS handshake suite was measured again later the same day at `94d9c5a6`, adding a PACE build on AWS-LC.

[Peer versions, configuration and replay](../../benchmarks/results/external-peers-2026-12/README.md) · [Trial records](../../benchmarks/results/external-peers-2026-12/raw)

## Results at a glance

PACE led 14 of the 16 HTTP/1.1 and HTTP/2 cases. With one worker, hyper led plaintext HTTP/1.1 at 64 bytes and H2O led HTTP/2 TLS at 4 KiB. In HTTP/3, H2O led at 64 bytes and PACE led at 4 KiB. Both PACE gateway backends exceeded nginx's median rate in all eight scenario and worker combinations.

With its default OpenSSL provider, PACE trailed rustls in all 12 handshake cases. Built with AWS-LC, the library rustls uses, PACE led 11 of them and rustls led TLS 1.2 X25519 ECDSA by less than 0.1%. MsQuic led the 64 MiB download. quiche led QUIC request/reply throughput and had the lowest p50 and p99. PACE led TCP echo throughput and p99, while libuv had the lowest p50. uWebSockets led all three WebSocket rates. PACE had the lowest p99 with eight 64-byte connections. Boost.Beast and tokio-tungstenite also exceeded PACE's rate on the single 16 KiB connection.

## HTTP/1.1 and HTTP/2

Thousands of requests/s. wrk used 32 or 64 persistent connections for one or four workers. h2load used the same connection counts with eight streams per connection. Three curl requests verified the protocol and every byte of the response before each two-second trial. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/http/summary.csv)

| Protocol | Workers | Body (B) | Trials | PACE | nginx | H2O | hyper | Go | PACE 72dee849 |
| :-- | --: | --: | --: | --: | --: | --: | --: | --: | --: |
| HTTP/1.1 | 1 | 64 | 9 | 81.4 [70.2–92.9] | 47.8 [44.3–52.3] | 56.8 [54.3–58.2] | **83.2** [70.9–86.9] | 36.3 [33.5–37.0] | 89.4 |
| HTTP/1.1 | 1 | 4,096 | 9 | **69.9** [65.5–73.5] | 45.9 [42.6–49.3] | 53.4 [48.5–54.8] | 68.8 [58.3–73.9] | 26.1 [25.8–26.4] | 64.2 |
| HTTP/1.1 | 4 | 64 | 5 | **369.5** [348.7–380.2] | 208.6 [202.3–221.4] | 242.0 [223.6–247.9] | 277.2 [264.4–285.0] | 137.7 [135.1–140.0] | 376.8 |
| HTTP/1.1 | 4 | 4,096 | 9 | **316.1** [300.3–327.8] | 196.9 [169.2–212.8] | 239.3 [210.9–249.0] | 249.8 [223.6–263.7] | 108.4 [106.7–111.5] | 319.5 |
| HTTP/1.1 TLS | 1 | 64 | 9 | **71.7** [65.7–76.0] | 30.3 [24.5–32.8] | 61.0 [59.1–65.0] | 63.7 [55.0–66.8] | 31.3 [30.9–31.9] | 69.7 |
| HTTP/1.1 TLS | 1 | 4,096 | 9 | **52.8** [51.0–61.1] | 27.7 [25.9–29.8] | 49.9 [46.6–52.6] | 49.9 [41.8–51.8] | 23.1 [22.9–23.4] | 53.1 |
| HTTP/1.1 TLS | 4 | 64 | 5 | **260.7** [245.5–266.3] | 131.2 [128.2–144.1] | 202.1 [201.5–205.8] | 229.4 [219.6–231.8] | 119.1 [118.4–121.4] | 263.7 |
| HTTP/1.1 TLS | 4 | 4,096 | 5 | **225.0** [205.5–229.5] | 121.9 [107.7–131.7] | 178.3 [170.5–181.3] | 193.9 [181.8–203.4] | 91.9 [89.1–92.1] | 220.5 |
| HTTP/2 | 1 | 64 | 5 | **304.2** [281.3–317.3] | 42.8 [41.3–46.9] | 270.1 [261.3–274.3] | 73.8 [68.5–79.1] | 19.4 [18.9–19.9] | 291.2 |
| HTTP/2 | 1 | 4,096 | 9 | **203.0** [182.4–209.3] | 42.0 [36.0–44.2] | 195.4 [169.4–201.3] | 55.6 [51.8–59.5] | 17.6 [16.6–17.8] | 194.5 |
| HTTP/2 | 4 | 64 | 9 | **755.4** [693.1–775.8] | 200.7 [167.1–207.3] | 717.5 [659.9–728.7] | 284.1 [249.6–291.2] | 76.2 [75.4–77.0] | 739.6 |
| HTTP/2 | 4 | 4,096 | 9 | **637.7** [603.7–657.2] | 187.7 [175.1–196.3] | 601.3 [591.8–606.8] | 213.6 [201.9–222.8] | 70.5 [69.0–71.8] | 641.5 |
| HTTP/2 TLS | 1 | 64 | 5 | **264.4** [259.2–270.4] | 41.8 [39.5–44.1] | 223.3 [201.3–224.8] | 63.1 [60.8–69.3] | 17.6 [17.2–18.1] | 254.1 |
| HTTP/2 TLS | 1 | 4,096 | 9 | 132.9 [126.8–138.1] | 37.7 [33.2–40.4] | **134.0** [126.8–138.0] | 42.4 [39.6–43.6] | 16.3 [15.9–16.6] | 127.3 |
| HTTP/2 TLS | 4 | 64 | 5 | **599.1** [596.1–608.0] | 209.8 [192.0–222.4] | 551.6 [528.3–576.4] | 243.3 [228.4–255.9] | 76.1 [75.5–77.3] | 613.0 |
| HTTP/2 TLS | 4 | 4,096 | 9 | **413.1** [404.3–434.5] | 161.4 [151.6–181.6] | 391.0 [380.7–406.7] | 167.9 [159.9–179.7] | 68.5 [67.2–69.1] | 419.5 |

## HTTP/3

Thousands of requests/s. One worker served eight connections with eight concurrent request loops each. The common PACE client checked each completed response. nginx and H2O enabled UDP segmentation offload. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/h3/summary.csv)

| Protocol | Workers | Body (B) | Trials | PACE | nginx | H2O | ngtcp2 | quiche | PACE 72dee849 |
| :-- | --: | --: | --: | --: | --: | --: | --: | --: | --: |
| HTTP/3 | 1 | 64 | 9/9/9/8/9 | 132.3 [127.2–136.8] | 75.7 [71.1–82.1] | **135.2** [131.8–136.9] | 57.8 [34.6–59.5] | 24.1 [21.2–26.1] | 134.0 |
| HTTP/3 | 1 | 4,096 | 9/9/8/8/9 | **78.4** [70.2–85.6] | 50.5 [46.9–55.9] | 56.0 [52.1–57.2] | 38.5 [36.0–40.4] | 16.1 [15.3–16.8] | 86.4 |

## TLS handshakes

Handshakes/s from the fixed libssl client. Each trial recorded 1,000 sequential TCP connects and handshakes after one untimed exchange. The client checked certificate, hostname, version, cipher, group, session reuse and clean shutdown. TLS 1.3 resumed cases issued one ticket per connection. The TLS 1.2 matrix uses full handshakes. The X25519/ECDSA case also advertises P-256 for the signing certificate and checks that X25519 was negotiated. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/tls/summary.csv)

The TLS table is from a separate session on 7 December at `94d9c5a6`, whose library code is identical to `bb662d2a`, with all four servers in one rotation. PACE's default cryptography provider is OpenSSL, which is the PACE column. rustls uses aws-lc-rs, so the PACE + AWS-LC column (`--crypto=aws-lc`, AWS-LC 5.12.0) compares the two TLS implementations on the same cryptography library. PACE + AWS-LC had the highest median in 11 cases. In TLS 1.2 X25519 ECDSA, rustls's median was 1,208.2 against 1,207.8.

A `perf` profile of the TLS 1.3 X25519 ECDSA full case sampled 417 µs of server CPU per connection for PACE on OpenSSL, 298 µs for PACE on AWS-LC and 331 µs for rustls. Kernel time was 94–109 µs for all three. Of the 119 µs between the two PACE builds, X25519 took 43 µs (85 against 42) and OpenSSL's EVP, provider and other non-primitive library code 52 µs (71 against 19). [Profile summary](../../benchmarks/results/external-peers-2026-12/raw/tls-profile/summary.csv) · [Profile driver](../../benchmarks/results/external-peers-2026-12/raw/tls-profile/profile.py)

| Version | Group | Certificate | Handshake | Trials | PACE | PACE + AWS-LC | OpenSSL | rustls | PACE 72dee849 |
| :-- | --: | --: | --: | --: | --: | --: | --: | --: | --: |
| 1.3 | X25519 | ECDSA | Full | 9 | 1,048 [1,007–1,068] | **1,183** [1,159–1,214] | 905 [842–918] | 1,168 [1,138–1,179] | 1,081 |
| 1.3 | X25519 | ECDSA | Resumed | 9 | 1,486 [1,440–1,537] | **1,728** [1,687–1,770] | 1,301 [1,262–1,311] | 1,672 [1,607–1,694] | 1,513 |
| 1.3 | X25519 | RSA | Full | 9 | 615 [594–621] | **655** [639–667] | 576 [562–581] | 646 [632–652] | 620 |
| 1.3 | X25519 | RSA | Resumed | 5 | 1,502 [1,476–1,523] | **1,721** [1,692–1,767] | 1,321 [1,271–1,329] | 1,633 [1,593–1,679] | 1,510 |
| 1.3 | P-256 | ECDSA | Full | 9 | 956 [935–971] | **1,094** [1,080–1,114] | 850 [838–860] | 1,063 [1,043–1,083] | 975 |
| 1.3 | P-256 | ECDSA | Resumed | 9 | 1,309 [1,278–1,327] | **1,489** [1,430–1,527] | 1,165 [1,136–1,204] | 1,437 [1,406–1,454] | 1,321 |
| 1.3 | P-256 | RSA | Full | 9 | 577 [560–584] | **612** [605–621] | 540 [530–548] | 603 [586–609] | 590 |
| 1.3 | P-256 | RSA | Resumed | 5 | 1,334 [1,294–1,341] | **1,507** [1,481–1,532] | 1,188 [1,178–1,208] | 1,431 [1,418–1,450] | 1,335 |
| 1.2 | X25519 | ECDSA | Full | 9 | 1,070 [1,044–1,083] | 1,208 [1,185–1,222] | 957 [945–972] | **1,208** [1,173–1,220] | 1,073 |
| 1.2 | X25519 | RSA | Full | 9 | 613 [593–627] | **664** [654–667] | 581 [566–591] | 656 [653–672] | 626 |
| 1.2 | P-256 | ECDSA | Full | 9 | 977 [967–997] | **1,116** [1,108–1,129] | 889 [872–899] | 1,106 [1,089–1,125] | 993 |
| 1.2 | P-256 | RSA | Full | 9 | 579 [576–589] | **625** [616–629] | 543 [523–550] | 619 [605–627] | 587 |

## QUIC transport

SecNetPerf used one connection, one bidirectional stream at a time, CUBIC, 4 MiB initial connection credit and 256 KiB initial stream credit. The client requested a 64 MiB download or repeated 64-byte request/reply exchanges on fresh streams. quinn used the same perf ALPN, request prefix and byte counts, with its normal UDP batching and pacing. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/quic/summary.csv)

| Workload | Trials | PACE | MsQuic | ngtcp2 | quiche | quinn | PACE 72dee849 |
| :-- | --: | --: | --: | --: | --: | --: | --: |
| 64 MiB download (MiB/s) | 9 | 548.8 [489.5–562.2] | **679.3** [646.6–692.5] | 483.8 [442.3–505.4] | 310.8 [303.3–338.1] | 460.6 [441.5–479.3] | 541.0 |
| 64 B round trips/s | 9 | 10,354 [9,999–10,582] | 9,063 [8,893–9,289] | 8,173 [8,023–8,327] | **10,685** [10,297–10,930] | 9,590 [9,079–9,706] | 10,315 |
| 64 B p50 (µs) | 9 | 90 [88–92] | 103 [101–105] | 113 [111–114] | **88** [85–91] | 95 [94–101] | 92 |
| 64 B p99 (µs) | 9 | 135 [128–142] | 152 [145–157] | 169 [159–171] | **130** [125–135] | 139 [137–145] | 128 |

## HTTP gateway

Thousands of requests/s for 4 KiB responses. The unchanged gateway driver ran five trials at each worker count and backend, using 32 persistent connections with 200 warm-up and 5,000 measured requests each. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/gateway.json)

| Scenario | Workers | PACE epoll | PACE io_uring | nginx | PACE 72dee849 (epoll / io_uring) |
| :-- | --: | --: | --: | --: | --: |
| Static files | 1 | 34.6 [31.3–35.8] | **58.8** [54.2–59.3] | 29.8 [28.5–32.0] | 33.5 / 58.6 |
| Static files | 4 | **88.6** [73.8–90.1] | 88.3 [83.8–90.9] | 68.3 [65.9–71.7] | 87.7 / 88.7 |
| Cached files | 1 | 68.9 [58.3–69.7] | **90.8** [90.6–95.8] | 53.8 [52.1–54.9] | 70.0 / 94.3 |
| Cached files | 4 | 83.2 [83.0–85.7] | **85.3** [81.6–87.7] | 73.4 [72.3–75.6] | 86.6 / 84.6 |
| Reverse proxy | 1 | 35.2 [35.0–38.0] | **46.3** [45.8–49.5] | 29.7 [24.9–32.5] | 37.1 / 47.9 |
| Reverse proxy | 4 | 92.7 [80.4–94.3] | **93.8** [86.9–96.4] | 90.3 [86.6–95.0] | 92.8 / 93.4 |
| Cached proxy | 1 | 69.1 [53.9–72.5] | **94.3** [89.1–98.0] | 26.0 [24.5–27.3] | 69.2 / 92.2 |
| Cached proxy | 4 | 87.7 [84.8–89.0] | **88.1** [86.5–90.2] | 71.6 [62.0–75.2] | 88.0 / 86.9 |

## TCP echo

One server CPU, eight persistent connections, 64-byte messages, one request in flight per connection. A blocking C++ client thread per connection ran 500 warm-up and 5,000 timed exchanges and compared every byte, including a connection and message sequence. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/tcp/summary.csv)

| Implementation | Trials | Round trips/s | p50 (µs) | p99 (µs) |
| :-- | --: | --: | --: | --: |
| PACE | 9 | **109,550** [106,818–110,626] | 71.86 [71.42–74.03] | **86.10** [83.28–97.77] |
| Asio | 9 | 103,792 [98,069–104,671] | 75.85 [75.44–80.60] | 92.78 [88.36–133.58] |
| libuv | 9 | 92,067 [88,339–93,908] | **70.07** [61.77–70.78] | 146.80 [139.10–150.77] |
| Tokio | 9 | 107,577 [104,705–110,582] | 72.80 [71.25–75.36] | 87.28 [83.49–99.36] |
| Go | 9 | 86,735 [81,995–88,447] | 78.11 [77.34–78.91] | 152.21 [151.40–160.76] |

## WebSocket echo

Binary RFC 6455 echo over cleartext TCP, with one server CPU, TCP_NODELAY and compression disabled. The raw-socket client checked the HTTP upgrade and accept hash, used a fresh random mask on each frame, and checked opcode, framing, length and every echoed byte. All peers used the same warm-up, timing barrier and per-connection request count as TCP echo. [Raw summary](../../benchmarks/results/external-peers-2026-12/raw/ws/summary.csv)

| Connections | Bytes | Implementation | Trials | Round trips/s | p50 (µs) | p99 (µs) |
| :-- | --: | --: | --: | --: | --: | --: |
| 1 | 64 | PACE | 9 | 23,202 [22,002–24,213] | 40.84 [39.23–42.65] | 72.74 [62.62–76.47] |
| 1 | 64 | uWebSockets | 9 | **24,987** [24,320–25,902] | **37.72** [36.70–38.80] | **67.98** [64.95–72.91] |
| 1 | 64 | Boost.Beast | 9 | 22,136 [21,437–23,305] | 43.15 [40.77–43.64] | 72.83 [68.90–82.00] |
| 1 | 64 | tokio-tungstenite | 9 | 21,187 [20,284–22,491] | 45.24 [42.76–46.83] | 76.05 [69.96–82.36] |
| 1 | 64 | gorilla/websocket | 9 | 19,612 [18,248–20,039] | 49.75 [49.23–52.72] | 82.70 [78.57–89.62] |
| 1 | 64 | ws | 9 | 11,762 [11,398–12,073] | 57.46 [55.90–61.59] | 528.39 [393.70–648.31] |
| 8 | 64 | PACE | 9 | 93,779 [89,110–97,979] | 84.20 [80.63–88.72] | **99.37** [94.64–102.28] |
| 8 | 64 | uWebSockets | 9 | **110,646** [103,367–112,365] | **52.09** [51.17–52.86] | 111.22 [109.41–114.01] |
| 8 | 64 | Boost.Beast | 9 | 80,798 [77,653–83,435] | 97.55 [94.82–101.84] | 113.77 [108.94–121.28] |
| 8 | 64 | tokio-tungstenite | 9 | 61,056 [59,138–62,570] | 129.78 [126.93–133.88] | 184.16 [180.47–193.64] |
| 8 | 64 | gorilla/websocket | 9 | 73,327 [71,133–74,099] | 95.00 [93.57–102.71] | 191.96 [186.71–196.83] |
| 8 | 64 | ws | 9 | 29,986 [27,594–33,274] | 217.54 [194.24–238.36] | 472.36 [422.62–515.91] |
| 1 | 16,384 | PACE | 9 | 13,074 [12,607–13,887] | 73.55 [69.87–76.14] | 118.44 [109.90–124.33] |
| 1 | 16,384 | uWebSockets | 9 | **14,845** [14,557–15,180] | **63.38** [61.81–64.77] | **106.64** [98.38–112.67] |
| 1 | 16,384 | Boost.Beast | 9 | 13,206 [12,897–13,751] | 73.04 [70.62–74.97] | 113.74 [108.43–122.37] |
| 1 | 16,384 | tokio-tungstenite | 9 | 13,110 [12,901–13,553] | 72.86 [70.91–74.13] | 116.54 [110.79–119.12] |
| 1 | 16,384 | gorilla/websocket | 9 | 10,021 [9,795–10,262] | 93.60 [92.45–95.96] | 172.28 [164.37–181.69] |
| 1 | 16,384 | ws | 9 | 7,299 [7,050–7,657] | 103.84 [96.22–108.56] | 983.74 [908.05–1,291.13] |

## Trial coverage

The tables include 1,504 successful trials. Every requested peer and workload has a measured result.

- In the first HTTP/3 run, H2O's curl readiness probe timed out in 64-byte trials 2, 5 and 9 and 4 KiB trial 5. After repeating both cases with all five peers, ngtcp2 timed out in 64-byte trial 2. Both ngtcp2 and H2O timed out in 4 KiB trial 9. Those three cells each use eight successful trials. [Initial ledger](../../benchmarks/results/external-peers-2026-12/raw/initial/h3/trials.jsonl) · [Final ledger](../../benchmarks/results/external-peers-2026-12/raw/h3/trials.jsonl)
- In the first WebSocket run, the probe closed TCP immediately after sending Close. The PACE benchmark server exited, invalidating its 27 trials. The client now waits for the close reply and TCP shutdown outside the timed window, and the tokio-tungstenite server flushes its queued close reply. A check of all 18 combinations passed, followed by 162 successful measurement trials across all six servers. [Initial ledger](../../benchmarks/results/external-peers-2026-12/raw/initial/ws/trials.jsonl) · [Close-handshake check](../../benchmarks/results/external-peers-2026-12/raw/ws-close-check.jsonl) · [Final ledger](../../benchmarks/results/external-peers-2026-12/raw/ws/trials.jsonl)

## Against the 6 December campaign

Four-worker 4 KiB HTTP/2 TLS went from 419.5 to 413.1 thousand requests/s. Single-worker 4 KiB HTTP/3 went from 86.4 to 78.4 thousand requests/s. The 64 MiB QUIC download went from 541.0 to 548.8 MiB/s, and TLS 1.3 X25519 ECDSA resumption on OpenSSL from 1,513 to 1,486 handshakes/s. The two campaigns used the same guest in separate sessions. The earlier TCP echo run used an unpinned combined server/client process and this one used separately pinned processes. The earlier campaign had no cross-library WebSocket measurement.
