# December 2026 performance campaign, Linux x86-64

[Performance report](../../../docs/performance/comparisons.md) · [1.0 rerun](../external-1.0-2026-12/README.md)

On 6 December 2026 we repeated the 1.0 comparison at PACE `72dee849cf54a2e424ba70293beb10c55e63684b`.
The Debian 13 KVM guest, peer binaries, drivers and workloads were the same as in the 1.0 rerun at `852c61d9`.
We also measured TCP echo on epoll immediately after the five comparison suites.

## What ran

- **Host.** Intel Xeon E5-2683 v4, 16 vCPUs, kernel 7.3.4, GCC 14.2.0, OpenSSL 3.5.9 and nginx 1.26.3.
- **Build.** [build.sh](../external-2026-12/build.sh) ran with the `pace` argument. This revision builds PACE's
  OpenSSL dependency with `-O3`. The [original campaign](../external-2026-12/README.md) records the peer revisions,
  build flags and replay commands.
- **Session.** [campaign.sh](campaign.sh) held the host's exclusive measurement lock. HTTP ran 12:01–12:12 UTC,
  HTTP/3 12:12–12:16, TLS 12:16–12:19, QUIC 12:19–12:21 and the gateway 12:21–12:27. The protocol suites rotated
  implementations on IPv4 loopback, with servers on CPUs 4–7 or 4 and load generators on CPUs 8–15 or 8.
  The gateway ran unpinned. [Suite status](raw/status)
- **HTTP/3 coverage.** The suite exited 1. H2O's curl readiness probe timed out (exit 28) in trial 6 of
  `h3-1-64`, leaving eight valid H2O trials there. The original campaign also saw readiness timeouts.
  Every other trial completed. [HTTP/3 trial ledger](raw/h3/trials.jsonl)

## Results

Cells give the median and observed minimum–maximum. The last column compares PACE with its median in the 1.0 rerun.
The [raw records](raw) retain manifests, trial ledgers, summaries and client and server output. `$RUN` denotes
the temporary fixture directory and `$ROOT` the synced repository.

### HTTP/1.1 and HTTP/2

Thousands of requests/s on persistent connections. wrk drove HTTP/1.1 and h2load drove HTTP/2 with eight
streams per connection. [HTTP summary](raw/http/summary.csv)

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

### HTTP/3

Thousands of requests/s with one server worker. The PACE client used eight connections with eight request loops each.
[HTTP/3 summary](raw/h3/summary.csv)

| Body (bytes) | Trials | PACE | nginx | H2O | ngtcp2 | quiche | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|--:|
| 64 | 9 (H2O 8) | 134.0 [123.6–137.4] | 76.6 [69.2–82.1] | 135.5 [133.9–138.0] | 59.3 [53.5–60.9] | 24.5 [21.6–26.6] | 68.7 |
| 4,096 | 9 | 86.4 [77.6–91.4] | 56.1 [51.7–58.3] | 57.8 [54.8–59.2] | 39.1 [36.3–40.8] | 16.9 [16.1–19.1] | 22.7 |

### QUIC transport

MsQuic's SecNetPerf client drove each server on one established connection. [QUIC summary](raw/quic/summary.csv)

| Workload | Trials | PACE | ngtcp2 | MsQuic | quiche | PACE 852c61d9 |
|:--|--:|--:|--:|--:|--:|--:|
| 64 MiB download (MiB/s) | 5 | 541.0 [517.6–544.1] | 482.3 [473.0–492.7] | 670.2 [654.1–675.9] | 331.6 [305.5–339.6] | 219.4 |
| 64-byte request/reply (req/s) | 9 | 10,315 [9,926–10,492] | 8,212 [7,885–8,291] | 8,811 [8,636–9,240] | 10,476 [10,118–10,828] | 8,538 |
| 64-byte request/reply p50 (µs) | 9 | 92 [89–95] | 115 [112–117] | 106 [103–110] | 89 [87–94] | 110 |
| 64-byte request/reply p99 (µs) | 9 | 128 [125–137] | 161 [154–166] | 148 [142–154] | 130 [123–133] | 150 |

### TLS handshakes

Handshakes/s from one libssl client, with 1,000 handshakes per trial. [TLS summary](raw/tls/summary.csv)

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

### HTTP gateway against nginx

Thousands of requests/s for 4 KiB bodies. Each of 32 persistent connections made 200 warm-up requests followed by
5,000 measured requests. Each configuration ran five times. [Gateway trials and summaries](raw/gateway.json)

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

### TCP echo on epoll

Immediately after the gateway run, under the same lock, we ran
`PACE_IO_BACKEND=epoll python3 scripts/run_baseline.py --suites tcp_echo --repeats 5`.
The synced tree had no Git metadata, so the [manifest](raw/tcp-echo-epoll/manifest.json) omits the revision.
The `pace_bench` binary came from `8dcf70cc`, configured with
`xmake f -m release --cc=gcc-14 --cxx=g++-14 --benchmarks=y`.
This revision changes only Darwin TCP writes relative to `72dee849`. We skipped io_uring echo because the build
lacked `--uring=y`.

PACE, standalone Asio 1.34.2 and libuv 1.52.1 (the xmake requirements) used identical blocking clients, one server
thread and eight persistent loopback connections. Each connection sent one 64-byte request at a time, with 500
warm-up and 5,000 measured requests per trial. PACE had the highest median throughput and lowest p99. libuv had the
lowest p50. [Echo summary](raw/tcp-echo-epoll/tcp-echo/summary.json) · [Every trial](raw/tcp-echo-epoll/tcp-echo/raw.jsonl)

| Library | Requests/s | p50 (µs) | p99 (µs) |
|:--|--:|--:|--:|
| PACE | 106,157 [103,778–111,228] | 72.58 [70.92–74.94] | 88.54 [84.56–101.94] |
| Asio | 101,156 [95,769–104,799] | 77.29 [75.34–78.36] | 93.11 [89.92–110.88] |
| libuv | 91,806 [73,634–95,168] | 70.06 [68.34–89.36] | 146.44 [139.47–189.21] |

## Against the 1.0 rerun

At four workers and 4 KiB, PACE's HTTP/2 over TLS rose from 245.4 to 419.5 thousand requests/s. With one worker,
4 KiB HTTP/3 rose from 22.7 to 86.4 thousand requests/s. QUIC bulk rose from 219.4 to 541.0 MiB/s, behind
MsQuic's 670.2 MiB/s. TLS 1.3 X25519 ECDSA rose from 807 to 1,081 full handshakes/s and from 1,069 to 1,513
resumed handshakes/s. One io_uring worker served 47.9 thousand uncached proxy requests/s, up from 27.1 thousand.
The two PACE revisions ran in separate sessions. Each peer comparison in the tables uses the same session.
