# External comparisons for 1.0, December 2026

[Performance report](../../../docs/performance/comparisons.md)

A rerun of the [December 2026 external comparisons](../external-2026-12/README.md) with PACE main at
`852c61d9c8e693fa2ad32482311ec93834bbf848`: 1.0.0-rc.1 with the gateway cache-hit fix and the HTTP/1 per-request
fix. The host, the peers and their builds, the drivers and the method are those of the earlier campaign; this
directory records only what differs and the results.

## What ran

- **Host.** The same Debian 13 x86-64 guest with 16 vCPUs on an Intel Xeon E5-2683 v4 (kernel 7.3.4, GCC 14.2.0,
  OpenSSL 3.5.9, nginx 1.26.3, wrk 4.1.0, h2load 1.64.0), on 5 December 2026.
- **Builds.** The repository at `852c61d9` was synced to the host and built with
  `benchmarks/results/external-2026-12/build.sh` and `build.sh quiche`, which also rebuild H2O, MsQuic, nghttp3,
  ngtcp2 and quiche at the pinned commits of the earlier campaign.
- **Suites.** [campaign.sh](campaign.sh) ran `run.py` for the `http`, `h3`, `tls` and `quic` suites with their
  default CPU sets (servers on 4–7 or 4, clients on 8–15 or 8), then `scripts/run_gateway_benchmarks.py` for the
  gateway against nginx with its defaults (one and four workers; epoll, io_uring and nginx; static files and reverse
  proxying with and without the cache; 32 connections, 5,000 requests each after 200 warm-up requests, 4 KiB bodies;
  five trials; no CPU pinning). All five ran in one session under the host's exclusive measurement lock, from
  19:17 to 19:44 UTC. No trial failed.
- **Differences from the earlier campaign.** The TLS suite used the driver's default of 1,000 handshakes per trial
  instead of the 800 recorded for the earlier TCP HTTP and TLS workloads. The earlier HTTP/3 rows came from two
  rotations because readiness probes timed out once in each; this rerun completed every HTTP/3 trial in one rotation.

## Results

Medians with the observed minimum–maximum range. The per-suite directories under [raw](raw) hold the manifests,
trial ledgers, CSV and JSON summaries and each trial's client and server output. `$RUN` names the temporary fixture
directory, as in the earlier campaign, and `$ROOT` the synced repository on the host.

### HTTP/1.1 and HTTP/2

Thousands of requests/s; the last column is PACE's median in the earlier campaign.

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

### HTTP/3

Thousands of requests/s, one server worker.

| Body (bytes) | Trials | PACE | nginx | H2O | ngtcp2 | quiche | PACE, earlier run |
|--:|--:|--:|--:|--:|--:|--:|--:|
| 64 | 5 | 68.7 [68.1–69.6] | 76.8 [76.4–78.6] | 138.7 [120.2–141.6] | 55.9 [51.7–56.6] | 28.3 [25.3–28.7] | 70.1 |
| 4,096 | 5 | 22.7 [19.5–22.9] | 59.9 [58.6–61.3] | 67.4 [65.2–68.3] | 41.1 [39.2–42.1] | 17.9 [16.8–18.5] | 22.4 |

### QUIC transport

| Workload | Trials | PACE | ngtcp2 | MsQuic | quiche | PACE, earlier run |
|:--|--:|--:|--:|--:|--:|--:|
| 64 MiB download (MiB/s) | 5 | 219.4 [214.4–249.4] | 480.8 [444.6–489.2] | 672.1 [629.1–684.8] | 328.5 [299.9–357.0] | 231.8 |
| 64-byte request/reply (req/s) | 9 | 8,538 [8,262–8,770] | 7,935 [7,812–8,317] | 8,929 [8,465–9,018] | 10,131 [10,022–10,502] | 8,788 |
| 64-byte request/reply p50 (µs) | 9 | 110 [107–114] | 114 [111–119] | 106 [104–111] | 93 [89–94] | 106 |
| 64-byte request/reply p99 (µs) | 9 | 150 [147–155] | 158 [153–164] | 145 [141–153] | 130 [127–132] | 153 |

### TLS handshakes

Handshakes per second.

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

### HTTP gateway against nginx

Thousands of requests/s.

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

## Against the earlier campaign

PACE's medians moved by −4% to +1% in HTTP/2, −2% to +1% in HTTP/3, −3% to +1% in TLS and −5% to −3% in QUIC.
Its HTTP/1.1 medians were 4–13% lower, with trial ranges that overlap the earlier ones in every case; the campaign
took no profiles to separate a change in PACE from host variation. The peers' medians also moved between the
campaigns: nginx by −7% to +9% in HTTP/1.1 and HTTP/2, H2O by −1% to +6%, and every QUIC peer by up to −5%.
The cached reverse proxy, which the gateway cache-hit fix targeted, served 53.2 thousand requests/s on epoll and
69.2 thousand on io_uring with one worker, against 45.5 and 62.7 thousand for 1.0.0-rc.1 in the
[release measurement](../release-1.0.0-rc.1-linux-x86_64/README.md); nginx served 26.6 and 26.4 thousand.
