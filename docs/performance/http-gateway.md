# HTTP gateway benchmarks

[简体中文](http-gateway.zh.md) · [Performance](README.md)

PACE's [gateway](../reference/gateway/README.md) and nginx serve the same static files and reverse-proxy
workloads. The tables below cover one and four frontend workers with and without caching.

The `paced` results below describe earlier releases. For current runs use the
[`http::app` benchmark guide](../../benchmarks/gateway_profiles/README.md).

## paced 1.3.1 and 1.3.2-dev on Linux

On 2026-12-24 we compared v1.3.1 (b831e341) and the development build with the empty-stream,
upload and buffered response changes. Both used GCC 14.2, `releasedbg` with frame pointers and
OpenSSL on Debian 13, Linux 7.3.4, Xeon E5-2683 v4. Four proxy workers shared CPUs 0–3, two
HTTP/1.1 origins used 4–9 and two Go clients used 10–15. All traffic stayed on loopback.
The proxy used keep-alive without caching or access logs. Each run used 32 persistent connections
and 16 streams per connection for HTTP/2. The 1 MiB POST returned 4 KiB.

The [individual trials](../../benchmarks/results/paced-1.3.2-linux/trials.csv) alternate build order.
Each column shows the median of three four-second runs after warm-up, with 1.3.1 first.
All 6,790,523 requests passed validation. CPU includes user and kernel time for the proxy only.

| Workload | Backend | Requests/s | p99 (ms) | CPU (µs/request) |
|---|---|---:|---:|---:|
| HTTP/2 TLS GET 1 KiB | io_uring | 70,341 → 95,361 | 12.867 → 9.838 | 56.76 → 41.87 |
| HTTP/2 TLS GET 1 KiB | epoll | 68,174 → 85,515 | 11.923 → 9.941 | 58.60 → 46.73 |
| HTTP/1.1 POST 1 MiB | io_uring | 3,555 → 4,614 | 15.109 → 9.418 | 1110.73 → 866.98 |
| HTTP/1.1 POST 1 MiB | epoll | 3,914 → 5,442 | 17.338 → 13.338 | 1021.11 → 734.47 |
| HTTP/1.1 GET 64 KiB | io_uring | 47,078 → 59,179 | 1.200 → 1.174 | 80.02 → 65.21 |
| HTTP/1.1 GET 64 KiB | epoll | 62,887 → 61,019 | 1.342 → 1.357 | 62.04 → 63.48 |

The README chart uses the `bench` rows only. Two additional ten-second epoll runs per build
(`check`) measured 61,551–63,127 requests/s for 1.3.1 and 53,447–60,962 for 1.3.2-dev on
64 KiB responses. This suggests a regression. The size of the drop varied across trials.

### Buffer reuse and stream allocation follow-up

The [follow-up trials](../../benchmarks/results/paced-1.3.2-linux/forwarding.csv) compare the
README chart's development build (ba504557) with the revised forwarding path (`followup`).
The same host and CPU layout ran three six-second trials per case. All 11,975,655 requests passed
validation. In this run v1.3.1 also served 59,052 requests/s on epoll with a 64 KiB response.
The earlier drop against v1.3.1 did not reproduce consistently. Compare within each run.

| Response | Backend | Requests/s | p99 (ms) | CPU (µs/request) |
|---|---|---:|---:|---:|
| HTTP/1.1 64 KiB | epoll | 60,520 → 64,517 | 1.370 → 1.511 | 64.71 → 59.66 |
| HTTP/1.1 64 KiB | io_uring | 58,666 → 59,171 | 1.396 → 1.357 | 66.58 → 65.22 |
| HTTP/2 TLS 1 KiB | epoll | 82,307 → 92,224 | 12.809 → 10.356 | 48.53 → 43.27 |
| HTTP/2 TLS 1 KiB | io_uring | 93,297 → 100,162 | 8.786 → 9.339 | 42.84 → 39.88 |

The proxy now retains the size of a completed response buffer for a full overwrite. A split
response can reuse that storage without zeroing it again. HTTP/2 and HTTP/3 use inline wakeups
and allocate storage for informational responses only when needed.

The [allocation counts](../../benchmarks/results/paced-1.3.2-linux/allocations.csv) come from
separate instrumented runs. For HTTP/2 on io_uring, calls to glibc malloc, calloc and realloc
fell from 50.82 to 41.33 per request. Requested bytes fell from 20,662 to 17,676 per request.
These process-wide totals include startup and warm-up and measure cumulative allocation volume.

Two additional ten-second trials per build (`confirm`, followup / base / base / followup)
validated 6,243,349 requests. For HTTP/2 on io_uring, throughput rose from 93,080 to 101,293
requests/s and p99 fell from 10.678 to 9.662 ms. For 64 KiB on epoll, throughput fell from
60,949 to 56,585 requests/s and p99 changed from 1.527 to 1.518 ms. The four-worker epoll
throughput gain in the shorter trials did not hold in this repeat.

In a separate [epoll diagnostic](../../benchmarks/results/paced-1.3.2-linux/epoll-workers.csv),
the same baseline served 55,333 requests/s with 3/7/10/12 connections per worker and 64,152
with 7/8/8/9. With that second distribution the revised build served 63,057 requests/s.
These eight-second trials recorded connection counts and thread CPU times independently.
With one worker and eight connections, two five-second trials per build showed throughput
rising from 15,597 to 16,500 requests/s and CPU falling from 63.66 to 60.12 µs/request.
The single-worker improvement does not establish a gain across four workers.

### TCP response scheduling on epoll

The [TCP trials](../../benchmarks/results/paced-1.3.2-linux/tcp.csv) compare `070a0b46` with
inline nonblocking writes and a 256 KiB scheduling budget for buffered HTTP/1 TCP transfers.
Both builds used the same host and CPU layout as above, with eight connections per worker.
The clients verified response bodies and upstream request counts. Each column shows the median
of three runs per build in alternating order. Latency starts when a client sends the request.

| Workload | Requests/s | p99 (ms) | Proxy CPU (µs/request) |
|---|---:|---:|---:|
| 64 KiB, next request on completion | 65,237 → 66,838 | 1.464 → 1.436 | 59.77 → 58.08 |
| 64 KiB, 40,000 requests/s offered | 39,993 → 39,992 | 0.816 → 0.884 | 75.55 → 76.80 |
| 4 KiB and 4 MiB, 28,200 requests/s offered | 28,187 → 28,188 | 4.064 → 2.279 | 77.30 → 79.50 |

The first workload ran for seven seconds, the others for five. In the mixed workload, 28 connections
each requested 4 KiB every millisecond and four each requested 4 MiB every 20 ms. The p99 for the
small requests alone fell from 3.424 to 1.711 ms, at a 2.8% increase in proxy CPU per request overall.
The p99 ranges overlapped for the first workload.

At 40,000 requests/s, two additional eight-second runs per build in reverse order gave
p99 values of 0.681 and 0.862 ms for the baseline and 0.951 and 0.679 ms for the candidate.
Across all five pairs the candidate had higher p99 in four. Median p99 rose 8.3%.
Including delays from the scheduled start on each connection, median p99 rose from
1.169 to 1.984 ms. One candidate run reached 68.280 ms by this measure. It includes
client scheduling and waiting for the previous response on that connection.
All 6,096,935 requests across the three workloads and the repeat passed validation.

### Adaptive HTTP/1 reads and standalone paced

On a reused plain TCP connection, the proxy starts with a 1 KiB read if the last forwarded
response had a head of at most 1 KiB and a fixed body larger than 8 KiB. More of the body
then goes directly into its destination. Longer heads can continue in 8 KiB windows.

The [follow-up trials](../../benchmarks/results/paced-1.3.2-linux/standalone.csv) used the same
host, CPU layout and 32 connections. With 64 KiB responses at 40,000 requests/s, three
six-second trials per build rotated the order of three `releasedbg` binaries.
The control used the HTTP/1 implementation from `070a0b46` with the rest of `3bf17974`.
The other two builds were `3bf17974` and that commit with adaptive reads.

| HTTP/1 implementation | p99 per run (µs) | Median p99 (µs) | Median scheduled p99 (µs) | CPU (µs/request) |
|---|---|---:|---:|---:|
| Control | 779, 779, 823 | 779 | 1,213 | 76.00 |
| `3bf17974` | 715, 801, 1,483 | 801 | 1,126 | 76.04 |
| Adaptive | 660, 797, 691 | 691 | 1,101 | 73.71 |

Adaptive reads reduced median p99 by 13.7% against `3bf17974`. The second pair differed
by only 4 µs. In the last run of `3bf17974`, p99 measured from scheduled arrival reached
115.977 ms including client queuing. All runs are included.

We also compared two `release` builds of the same revised sources. The standalone build
linked the installed package. Each case ran twice for four seconds in reverse order
on the second pass. Each cell gives the mean requests/s and the mean of the two
p99 values in µs. Clients sent the next request immediately after each response.

| Body | Observability | In-tree | Standalone |
|---|---|---:|---:|
| 4 KiB | Off | 98,255 / 1,367 | 97,444 / 1,341 |
| 4 KiB | Metrics and JSON access log | 96,871 / 1,292 | 98,628 / 1,237 |
| 64 KiB | Off | 66,169 / 1,685 | 65,467 / 1,566.5 |
| 64 KiB | Metrics and JSON access log | 61,745 / 1,253 | 61,385 / 1,335 |

Across these four cases, standalone throughput stayed within 2% of the in-tree build.
Enabling observability reduced standalone 64 KiB throughput by 6.2%. Logging used a
65,536-entry queue and a file on tmpfs. We scraped counters outside the timed interval
and counted lines after shutdown. Disk logging and frequent scraping can cost more.

At a fixed 40,000 requests/s for 64 KiB on the standalone build, mean p99 was 0.815 ms
with observability off, 0.807 ms with metrics alone and 1.155 ms with metrics and logging.
Proxy CPU per request was 76.15, 77.60 and 78.90 µs respectively. These are two five-second
runs per setting, with the order reversed in the second pass. Metrics alone were within the
run-to-run variation. Both runs with logging had higher p99 than any run without logging.

All 8,811,034 measured requests passed validation, including one mixed-load check per
revised and baseline build. The logging runs produced 2,950,941 lines including warm-up,
with no reported drops or write failures.

### Access log scheduling

We repeated the fixed-rate test with two in-tree `release` builds, epoll, metrics
and a JSON log on tmpfs. The queue held 65,536 entries. The candidate reserves
two buffers and waits up to 10 ms or 512 entries per batch. The writer sleeps
indefinitely after an empty window. Both builds used the default OS scheduler.

The [16 runs](../../benchmarks/results/paced-1.3.2-linux/logging.csv) include three
alternating pairs at 40,000 requests/s with 64 KiB responses. Each run lasted five
seconds. The last column sums runnable time spent waiting for a CPU across the four
busiest proxy threads from Linux `schedstat`. Times in the last three columns are
medians across runs.

| Build | Service p99 by run (µs) | Service p99 (µs) | p99 from scheduled arrival (µs) | CPU wait (ms) |
|---|---|---:|---:|---:|
| `7a17c419` | 1,148, 1,177, 1,540 | 1,177 | 2,290 | 601 |
| 1.3.2 candidate | 936, 918, 1,038 | 936 | 2,294 | 289 |

Service p99 fell 20.5%. Including client queuing, median p99 barely changed.
The last baseline run reached 44.756 ms from scheduled arrival. With metrics alone,
the candidate recorded 889 and 830 µs service p99.

In two four-second closed-loop runs per case with metrics and logs, mean throughput
went from 96,657 to 97,430 requests/s at 4 KiB and from 62,688 to 62,576 at 64 KiB.
All 4,155,481 timed requests passed validation. The logs contained 3,757,273 lines
including warm-up, with no reported drops or write failures. These results exclude
disk latency.

## PACE 1.3.0 on Linux x86-64

Each cell gives **requests per second / p99 in microseconds**. These are medians of five 30-second
runs on a single Debian 13 host with a Xeon E5-2683 v4. Four clients check every response byte.
All four front ends match the Host and path, balance over two local origins, reuse HTTP/1.1
connections and run without caching or access logging. Pingora is the [benchmark proxy](../../benchmarks/pingora/src/main.rs)
built on Pingora 0.9.1. The 80 trials verified 182,096,949 responses with zero recorded errors.

| Workers | Connections | Body | `paced` epoll | `paced` io_uring | nginx 1.26.3 | Pingora |
|--:|--:|--:|--:|--:|--:|--:|
| 1 | 32 | 4 KiB | 34,965 / 1,320 | **43,976 / 794** | 32,164 / 1,155 | 11,757 / 3,306 |
| 4 | 32 | 4 KiB | 134,014 / 406 | **142,853 / 323** | 115,875 / 423 | 39,659 / 1,273 |
| 4 | 256 | 4 KiB | 132,811 / 2,987 | **178,540 / 1,799** | 117,593 / 2,732 | 40,492 / 11,542 |
| 4 | 32 | 64 KiB | 61,330 / 921 | 52,293 / 924 | **63,374 / 723** | 16,056 / 3,184 |

With four workers and 4 KiB responses, io_uring served 6.6% more requests per second than epoll at
32 connections and 34.4% more at 256. At 256 connections, front-end CPU time per request was
22.38 µs on io_uring and 30.11 µs on epoll. For 64 KiB at 32 connections nginx had the highest median
throughput and the lowest p99. Its throughput range overlapped that of `paced` on epoll.

A [separate paired experiment](../../benchmarks/results/paced-1.3.0-linux/forwarding.md) alternated the
old and new fixed-length response readers on the same 64 KiB workload. Reading split responses
directly into the destination body increased median throughput by 38.02% on epoll and 35.83% on
io_uring. Both improved in all six pairs. These percentages compare builds of `paced`.

The [earlier ARM64 experiment](../../benchmarks/results/paced-uring-2026-12-19/README.md) observed
smaller submissions per ring when 32 connections were split across four workers. More connections
can improve batching, but response size also changes the result. Measure both on the target machine.

[Trial ranges, client and origin CPU, memory, reuse and headers](../../benchmarks/results/paced-1.3.0-linux/focused.md)
· [Builds and limitations](../../benchmarks/results/paced-1.3.0-linux/README.md)

## HTTP/2 tail latency on Linux ARM64

A separate [controlled-load test](../../benchmarks/results/paced-1.3.0-linux/profiles.md#http2-recheck)
scheduled 4,000 requests/s across four TLS connections, with eight streams per connection and four
workers. Each value is the median of three 20-second runs. Enabling `TCP_NODELAY` on HTTP/2 server
sockets brought service p99 down from 41.41 to 2.50 ms on epoll and from 45.19 to 2.59 ms on io_uring.
The io_uring service p50 rose from 0.88 to 1.21 ms. The corresponding p99 in the later run was 2.02 ms
for nginx and 2.52 ms for Pingora. Service time starts at request dispatch and includes reading and
validating the response. The report also shows lateness from the scheduled arrival time.

## December 2026 performance campaign

PACE `72dee849` ran against nginx 1.26.3 on 6 December on the Debian 13 Xeon guest. The load generator
used 32 connections and 4 KiB bodies, with 200 warm-up and 5,000 measured requests per connection. Each
configuration ran five times without CPU pinning. Values are medians and observed min–max in thousands of
requests/s. The last column gives PACE's epoll and io_uring medians from the 1.0 rerun.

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

One io_uring worker served 3.58 times as many cached proxy requests/s as nginx and 1.56 times as many
uncached. Both PACE backends had higher median rates than nginx in all eight cases. With four workers on the
uncached proxy, all three medians fell within 1% and the trial ranges overlapped.
[All gateway trials](../../benchmarks/results/external-perf-2026-12/raw/gateway.json) · [Campaign record](../../benchmarks/results/external-perf-2026-12/README.md)

## 1.0 rerun

On 5 December 2026 the gateway runner measured PACE main at `852c61d9`, after 1.0.0-rc.1 with the cache-hit and
HTTP/1 per-request fixes, against nginx 1.26.3 on the Linux benchmark host of the
[external comparisons](comparisons.md): 32 connections, 4 KiB bodies, five trials, no CPU pinning. With one worker,
PACE on io_uring served cached reverse-proxy requests 2.6 times as fast as nginx and static files 13% faster; nginx
served uncached reverse-proxy requests 12% faster than PACE on io_uring and 68% faster than PACE on epoll. With four
workers, PACE led every scenario except the uncached reverse proxy. Thousands of requests/s:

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

[Trials and summaries](../../benchmarks/results/external-1.0-2026-12/raw/gateway.json) · [Record](../../benchmarks/results/external-1.0-2026-12/README.md)

## December 2026 gateway CPU follow-up

In the initial uncached proxy screen, combining the final HTTP/1 head and buffered body brought the frontend from
three sends per request to two. The proxy also avoids temporary allocations for common keep-alive and upstream
selection paths. Compared with the development parent, the candidate cut median frontend CPU per request from
64.17 to 58.54 µs at one epoll worker and from 57.71 to 52.08 µs at four in the paired screen.

The reviewed build coalesces trailer-free bodies up to 16 KiB. The runner pins each binary's transport
settings and captures frontend CPU before the client sorts latency samples or closes sockets.
In a repeat comparison with the original development parent, the reviewed build used less frontend CPU at both
worker counts, from 64.48 to 62.29 µs per request at one epoll worker and from 60.10 to 52.19 µs at four.
The five-trial medians below compare the reviewed build with rebuilt v0.6.1 and nginx, using the same
PACE origins and load generator. All 9.6 million timed responses passed validation.

| Uncached proxy requests/s | PACE epoll | v0.6.1 epoll | PACE io_uring | v0.6.1 io_uring | nginx (epoll sweep) |
|:--|--:|--:|--:|--:|--:|
| 1 worker | 17,924 | 17,904 | 26,652 | 18,558 | 29,628 |
| 4 workers | 48,432 | 65,907 | 71,542 | 63,215 | 76,929 |

The epoll candidate spent 55.75 and 51.62 µs of frontend CPU per request, against 55.81 and 46.00 µs for
v0.6.1. The median paired throughput change against v0.6.1 was +0.2% at one epoll worker and −19.5% at four.
Against `14e2935`, the 4 KiB workload still took two epoll send attempts per request. The median paired
four-worker throughput fell 10.4% on epoll and 11.0% on io_uring.
Every PACE frontend and origin reports its serving contexts' effective backends. The runner marks CPU and memory
invalid when frontend process snapshots are incomplete or process identities change.
[Raw trials, call counts and profiles](../../benchmarks/results/gateway-cpu-2026-12/README.md).

### CPU-pinned follow-up

With the frontends, origins and load generator assigned separate Linux CPU sets, nine rotating pairs put
the four-worker epoll throughput gap at −0.8%, down from −19.5% in the earlier unpinned pairs.
The median rates for the reviewed build and v0.6.1 were 62,612 and 65,457 requests/s.
Frontend CPU remained higher at 51.06 versus 46.75 µs per request. The pinned call graphs estimate
4.14 versus 1.96 µs of userspace forwarding per request.
[Pinned trials and frontend profiles](../../benchmarks/results/gateway-cpu-2026-12/README.md#cpu-pinned-follow-up).

The shorter buffered forwarding path cut median paired frontend CPU per request by 2.8% against
`4233a7b` at four epoll workers. In a separate direct comparison with v0.6.1, it reached 57,446 versus
57,524 requests/s (−0.3% paired) and used 50.81 versus 49.06 µs of CPU per request (+3.6% paired).
[Direct comparison](../../benchmarks/results/gateway-cpu-2026-12/raw/pinned/forwarding-v061-epoll.json).

## December 2026 reverse proxy rerun

The PACE 1.0 development build and nginx 1.26.3 completed all 120 trials in the baseline runner's
matrix on the Debian 13 Linux host. The load generator validated 19.2 million timed responses
over 32 persistent connections with 4 KiB bodies. All proxy variants used the same PACE origins.

| Uncached proxy | PACE epoll | PACE io_uring | nginx |
|:--|--:|--:|--:|
| 1 worker, median requests/s | 15,059 | 22,718 | 31,757 |
| 4 workers, median requests/s | 49,336 | 53,675 | 91,477 |

[December method, ranges, and every trial](../../benchmarks/results/quic-throughput-2026-12/README.md#http-gateway).

## PACE 0.5.0 results · November 2026

This matrix used the PACE 0.5.0 release source on 3 November on WSL2 (Intel Core Ultra 7 270K Plus, GCC 13.3.0).

![HTTP gateway throughput, complete matrix](assets/gateway-0.5.0.svg)

32 persistent connections, 4 KiB response bodies, one outstanding GET per
connection, 10,000 measured + 200 warmup requests per connection, five rotating
trials per case. All **51.2 million measured responses** in the 160-trial matrix
are checked byte for byte by the independent epoll load generator. Fresh
frontends and caches per trial. The default PACE backend is epoll; io_uring
results are shown separately, never selected on a best-of basis.

“Before” is the previous optimized PR head `a343fa6`, not the older unoptimized
gateway. Both versions use the same final-version origin servers in this
matrix. nginx 1.30.6 uses sendfile, TCP_NODELAY, reuseport, persistent upstreams,
no access log and no proxy retry. Proxy cases use two identical PACE epoll
origins with two workers each for every frontend. The runner retains complete
nginx configurations, source/binary hashes, host load, every trial and resource
measurements. PACE response caching is in memory; nginx proxy caching uses its
file cache, and nginx static caching uses open_file_cache. These policies are
not equivalent cache implementations.

| Workload | Workers | Backend | Requests/s | Trial min–max | p50 µs | p95 µs | p99 µs | Frontend CPU µs/request |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| static | 1 | PACE before · epoll | 184,487 | 178,149–186,246 | 158.88 | 298.37 | 373.00 | 5.38 |
| static | 1 | PACE 0.5 · epoll | 190,946 | 169,725–191,251 | 155.04 | 287.60 | 337.39 | 5.25 |
| static | 1 | PACE 0.5 · io_uring | 175,332 | 163,945–189,000 | 173.01 | 227.58 | 287.14 | 5.66 |
| static | 1 | nginx | 210,538 | 207,140–212,542 | 147.00 | 180.54 | 250.79 | 4.69 |
| static | 4 | PACE before · epoll | 287,613 | 280,739–294,223 | 105.37 | 155.49 | 196.77 | 9.09 |
| static | 4 | PACE 0.5 · epoll | 290,836 | 283,034–291,532 | 103.88 | 153.75 | 204.15 | 8.84 |
| static | 4 | PACE 0.5 · io_uring | 255,237 | 252,062–260,064 | 116.77 | 175.34 | 237.22 | 9.94 |
| static | 4 | nginx | 241,251 | 237,237–250,096 | 119.63 | 186.06 | 226.37 | 8.16 |
| static_cached | 1 | PACE before · epoll | 257,779 | 219,919–258,555 | 113.77 | 213.48 | 248.75 | 3.88 |
| static_cached | 1 | PACE 0.5 · epoll | 263,933 | 250,645–267,339 | 111.20 | 207.83 | 241.09 | 3.78 |
| static_cached | 1 | PACE 0.5 · io_uring | 248,081 | 214,933–255,798 | 122.94 | 156.36 | 228.47 | 4.00 |
| static_cached | 1 | nginx | 249,617 | 244,545–254,477 | 124.77 | 153.25 | 196.12 | 4.00 |
| static_cached | 4 | PACE before · epoll | 281,308 | 276,727–286,781 | 100.46 | 156.84 | 182.88 | 7.12 |
| static_cached | 4 | PACE 0.5 · epoll | 281,368 | 276,068–294,303 | 103.12 | 159.95 | 185.66 | 7.16 |
| static_cached | 4 | PACE 0.5 · io_uring | 260,508 | 256,960–263,847 | 107.98 | 169.63 | 197.83 | 7.69 |
| static_cached | 4 | nginx | 241,384 | 239,011–250,251 | 120.41 | 185.55 | 217.01 | 7.34 |
| proxy | 1 | PACE before · epoll | 98,546 | 97,121–99,982 | 314.73 | 439.59 | 525.57 | 10.16 |
| proxy | 1 | PACE 0.5 · epoll | 103,028 | 102,280–103,197 | 299.42 | 420.81 | 500.45 | 9.69 |
| proxy | 1 | PACE 0.5 · io_uring | 109,958 | 108,450–110,612 | 282.77 | 334.03 | 455.13 | 9.06 |
| proxy | 1 | nginx | 139,601 | 137,656–142,471 | 221.78 | 270.63 | 369.26 | 7.09 |
| proxy | 4 | PACE before · epoll | 269,945 | 239,782–286,135 | 104.80 | 152.46 | 239.87 | 12.28 |
| proxy | 4 | PACE 0.5 · epoll | 270,139 | 252,701–291,134 | 104.73 | 164.40 | 257.85 | 12.47 |
| proxy | 4 | PACE 0.5 · io_uring | 238,510 | 208,780–260,870 | 119.10 | 175.46 | 248.78 | 13.19 |
| proxy | 4 | nginx | 293,050 | 278,282–297,445 | 102.08 | 152.66 | 206.93 | 10.78 |
| proxy_cached | 1 | PACE before · epoll | 256,413 | 217,970–266,831 | 111.91 | 212.27 | 261.06 | 3.84 |
| proxy_cached | 1 | PACE 0.5 · epoll | 244,817 | 224,733–268,232 | 117.06 | 212.30 | 289.91 | 4.09 |
| proxy_cached | 1 | PACE 0.5 · io_uring | 253,515 | 215,893–256,257 | 120.97 | 164.76 | 223.34 | 3.94 |
| proxy_cached | 1 | nginx | 178,187 | 172,769–179,592 | 174.43 | 206.28 | 272.53 | 5.56 |
| proxy_cached | 4 | PACE before · epoll | 283,020 | 280,946–297,374 | 100.24 | 158.00 | 191.52 | 7.25 |
| proxy_cached | 4 | PACE 0.5 · epoll | 284,299 | 269,110–294,829 | 100.55 | 158.59 | 212.08 | 7.38 |
| proxy_cached | 4 | PACE 0.5 · io_uring | 259,037 | 248,411–274,988 | 109.72 | 174.36 | 227.24 | 7.81 |
| proxy_cached | 4 | nginx | 241,976 | 227,498–248,812 | 116.36 | 186.46 | 247.19 | 9.12 |

The four-worker uncached proxy is essentially flat in throughput (+0.1%) and
its p99 is worse (239.87 → 257.85 µs). The single-worker cached proxy drops
4.5% in this complete matrix, with wide, overlapping trial ranges; a longer
follow-up is recorded below. Small multicore changes should not be interpreted
as demonstrated scaling gains. io_uring improves the one-worker uncached proxy
relative to epoll here but loses in several other cases; it remains opt-in.

## Longer cached-proxy confirmation

After the complete matrix, the same frozen binaries were compared in seven alternating baseline/epoll pairs per worker count, with 20,000 measured requests per connection (17.92 million checked responses total). This is a separate follow-up, not a replacement for the matrix or its chart.

| Workers | Before requests/s | 0.5.0 requests/s | Change | Median paired ratio |
|---:|---:|---:|---:|---:|
| 1 | 250,183 | 268,423 | +7.3% | 1.009 |
| 4 | 284,432 | 295,179 | +3.8% | 1.038 |

The single-worker drop from the original matrix does not recur in this longer window; multicore throughput remains close and variable. This does not establish a universal improvement or eliminate the observed tail-latency regressions. Both sessions remain public. [All confirmation trials](../../benchmarks/results/linux-release-0.5.0/proxy-cache-confirmation.json).

## Why the 0.5.0 reverse proxy trailed nginx

With 1 frontend worker(s), uncached PACE epoll proxy throughput changes from **98,546 to 103,028 requests/s (+4.5%)**. nginx reaches 139,601; PACE is 26.2% below it in this case.

With 4 frontend worker(s), uncached PACE epoll proxy throughput changes from **269,945 to 270,139 requests/s (+0.1%)**. nginx reaches 293,050; PACE is 7.8% below it in this case.

The remaining difference has identifiable implementation costs, not evidence
of a global proxy lock. PACE owns each request/response as strings and vectors,
parses the upstream HTTP message completely, then validates and re-encodes it
for the downstream connection. Fixed bodies still pass through pending/body
and encoded-wire buffers. Each exchange also owns a structured cancellation
boundary, timer and callback registrations. nginx uses request pools and
buffer chains in its dedicated upstream engine (`ngx_http_request.c`,
`ngx_http_upstream.c` in the measured nginx source). These design differences
explain plausible remaining work; this report does **not** assign an unsupported
percentage of CPU time to each one.

This iteration reserves header storage once, visits token lists without a
temporary owning vector, bypasses body-reader coroutines when the complete
fixed-length body is already buffered, and removes a pass-through upstream
coroutine. A separate Linux/glibc allocation census finds **62.03 → 52.04
allocation calls per exchange (16.1% fewer)** on one frontend thread. It includes
startup/warmup and is intrusive; its timings are discarded. It measures calls,
not allocated bytes, peak memory, cache misses or nginx allocation behavior.
[Allocation counters](../../benchmarks/results/linux-release-0.5.0/proxy-allocations.json)
and [probe source](../../benchmarks/diagnostics/allocation_probe.c) are preserved.

Per-worker pools/cursors remain reactor-owned. The earlier reactor-local cache
snapshot, isolated hit counters and generation invalidation reduce shared
hot-key writes; see the [cache investigation](history/gateway-optimization-2026-11-03.md). Shared
cache misses/mutations still lock shards, and service ownership still has shared
reference counts. No hardware cache-miss or false-sharing improvement is
claimed: this WSL2 host does not expose the needed PMU counters. The earlier
four-worker cached-proxy regression is retained in that report; it is not erased
by changing the baseline in this follow-up.

A specialized streaming/buffer-chain proxy could remove more copies and owned
objects, but requires explicit backpressure, framing, cancellation and cache
contracts. This release retains bounded full-body buffering and total deadlines;
it does not disable validation, retry requests or drop cancellation to win the
benchmark.

## Measurement limits

The single HTTP load-generator thread and loopback TCP can limit scaling;
four-worker results are not a server capacity ceiling. The host is shared, so
ranges include scheduling interference. Frontend CPU comes from /proc process
trees around the measurement barrier, has tick granularity, and excludes the
separate origin processes. Gateway JSON also retains summed process VmHWM:
that includes warmup and can double-count shared pages; it excludes the kernel
page cache and is not comparable to the TCP executable’s memory figure. This
closed-loop workload does not correct coordinated omission or predict WAN,
TLS, large-body or overloaded-service latency.

[Every gateway trial and configuration](../../benchmarks/results/linux-release-0.5.0/gateway.json) ·
[Reproduction and exploratory results](../../benchmarks/results/linux-release-0.5.0/README.md) ·
[Earlier nginx matrix, same day](history/gateway-matrix-2026-11-03.md) ·
[HTTP/WebSocket/HTTP2/HTTP3 investigations](protocols.md)

[Ownership and router measurements](history/ownership-review-2026-11.md) · [Historical QUIC backend comparison](../../benchmarks/results/quic-backends-2026-11-18/README.md)
