# PACE 1.3.0 gateway measurements on Linux

[Four Host workloads](focused.md) · [Before and after](forwarding.md) · [Extended controls](matrix.md) · [Feature profiles](profiles.md) · [Original build and run instructions](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/gateway_profiles/README.md)

## How to read these results

Start with the [x86-64 comparison](focused.md). It runs the same Host-aware proxy workload on
four front ends. The base case has four workers, 32 client connections and a 4 KiB body.
The other cases change just the worker count, connection count or body size. Compare front ends
within a row group. Different machines, load generators and build configurations have separate tables.

| Table | Host and tools | Workload |
|:--|:--|:--|
| [Host routing](focused.md) | Debian 13 x86-64, Linux 7.3.4+deb13, Xeon E5-2683 v4, 16 logical CPUs, GCC 14.2.0, xmake 2.9.9, rustc 1.97.0, nginx 1.26.3 | Four workloads, five 30 s rotations |
| [Split responses](forwarding.md) | Same Debian environment and client binaries | 64 KiB, four workers, 32 connections, six 30 s pairs per backend |
| [Extended controls](matrix.md) | Ubuntu 26.10 ARM64 guest on Apple M6, Linux 7.3.0-9, 12 vCPUs, GCC 15.3.0, xmake 3.1.0, rustc 1.97.1, nginx 1.30.4 | Earlier build, Host and fixed routing, response buffering and fixed arrival rates |
| [Feature profiles](profiles.md) | Same Ubuntu environment, Go 1.27.4 clients, TLS builds | Four workers, three 20 s rotations at a controlled rate |

## What changed on the Debian host

For 4 KiB at 32 connections, `paced` on epoll scaled from 34,965 to 134,014 requests/s as the worker
count rose from one to four. The io_uring result grew from 43,976 to 142,853 requests/s. Its lead
over epoll narrowed from 25.8% to 6.6%. With 256 connections and four workers, io_uring handled
178,540 requests/s with a median p99 of 1,799 µs. The corresponding epoll values were 132,811 and
2,987 µs. The [earlier submission counts](../paced-uring-2026-12-19/README.md) offer one explanation
for the effect of concurrency. This Debian comparison measures throughput and CPU time directly,
without instrumenting submissions.

At 64 KiB and 32 connections nginx served 63,374 requests/s, `paced` on epoll 61,330, `paced` on
io_uring 52,293 and the Pingora proxy 16,056. The first two throughput ranges overlap. nginx's
median p99 was 723 µs compared with 921 µs on epoll and 924 µs on io_uring. The two PACE backends
consumed 63.44 and 76.01 µs of front-end CPU time per request. This difference does not identify
which part of the kernel or application accounts for the extra work.

## Which binaries ran

The 450 source hashes in the Debian main comparison match `33abf730`. Both Debian comparisons use
this plain release build for the optimized server. For the paired comparison,
only the `paced` front end alternates. The older executable uses `src/http1/http1.cpp` from
`168202bd`. A partially received response with a known length now goes straight into the owned
body in bounded windows. This avoids a second body-sized allocation on the pooled connection
and copying the whole response out of it. The parser checks the response limit before growing
the buffer. Complete, chunked and streamed responses use their existing paths.

In the [paired check](forwarding.md) both backends completed more requests on the new build
in all six pairs. At 64 KiB the median throughput rose 38.02% on epoll and 35.83% on io_uring.
Median peak RSS fell from 13.25 to 7.46 MiB and from 16.95 to 8.72 MiB, respectively.
The optimized server, origin and client executable hashes and the measurement script hash match
the main Debian comparison. Each table uses its own timings and rotation order. The paired change
is the ratio of the two medians from that experiment.

Of the 410 recorded ARM64 control source files, 409 match `476149f2`. The only change was the
1.3.0 version header. This executable predates the split-response change. The first 528 measurements ran before the guest started additional
builds. Later measurements overlapped lower-priority builds on CPUs 4–11 and functional checks.
Use this series for routing and buffering diagnostics. Scheduling and shared memory bandwidth
can affect tail latency. The ARM table cannot establish the gain from the new read path.
The original scheduled client used at least the nominal interval as its denominator. With sparse
arrivals it could exit immediately after the final response. The new client explicitly waits
for the end of the interval, covered by a one-request-per-second regression test.

## What each comparison measures

The [site workload](../../http_gateway.cpp) uses `Host: localhost` and `/data.bin`. Each front end must
return 404 for an unknown host. The [TOML-configured server](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/pace.toml)
and the hand-written `http::app` use the same listener and proxy settings. The benchmark
generates a `/` prefix, ephemeral ports and a 256-entry idle limit in place of the example settings.
Both pick from two upstreams by round robin. The fixed-route test uses `http1::app`, the nginx
default server and the [Pingora proxy](../../pingora/src/main.rs) with its Host check disabled.
The fixed-route result describes the library. Use the site rows for `paced`.

The main comparison uses HTTP/1.1 in both directions, no access logs and no response cache.
Each upstream sees the same body format. All clients validate the status, content length and
every response byte. The runner reconciles request counts including warmup. It records the share
served on reused origin connections and the response head size observed on the wire. A pool size
of 256 applies per upstream per worker for PACE, per upstream group per worker for nginx, and to
the configured Pingora pool. PACE may retry a GET on a stale pooled connection before response
bytes arrive. nginx has `proxy_next_upstream off`. Pingora 0.9.1 counts the initial attempt toward
`max_retries = 1`. These semantics can matter on unhealthy connections.

nginx buffers responses with eight 64 KiB buffers and disables temporary response files. The separate
`nginx-stream` control turns buffering off with the same 64 KiB response and 32 connections.
Both Linux builds use xmake's liburing 2.12. PACE uses completion mode with multishot accept for io_uring and disables TCP zero-copy in both
I/O modes. The runner checks worker reports or descriptors to rule out silent backend fallback.

## Timing and resource accounting

All requests stay on the measurement host's loopback. The front end runs on vCPU 0 or 0–3. Two independent
two-worker epoll origins use 4–5 and 6–7. Four independent [epoll clients](../../http_load.cpp)
use one vCPU each on 8–11. Affinity separates the roles within Linux. The ARM64 guest's vCPUs can still
move among physical cores. Each response size has three preflight trials of three seconds
with 256 connections to check origin and client CPU headroom.
The table also gives the highest utilization over the main 30-second measurements.
On Debian the busiest origin reached 76.5% of its two CPUs and the busiest client 75.5% of one CPU.
In the ARM64 fixed-route control at 256 connections and 64 KiB, one load process reached 90.2%
with nginx. The origin peak across the ARM64 controls was 89.4%. Treat these high-load results
as throughput of the entire loopback setup. They may understate the front end's capacity.

Each of five rounds rotates the front ends, starts fresh processes and warms each connection with
200 requests. The clients wait for the same start signal. The timer covers the slowest client,
including the final replies. Processes stay alive through CPU and RSS sampling. The primary workload
keeps one request outstanding per connection. Two scheduled arrival tests use 32 connections and
4 KiB responses. Latency there starts at the planned arrival and includes any wait for a free
connection. Throughput under an imposed rate describes completed work at that rate.

For each trial the four client histograms merge at one-microsecond resolution. Reported p50,
p95 and p99 are medians of those per-trial percentiles. CPU time counts user plus kernel time in
the front-end session. Peak RSS sums process high-water marks, including the nginx master and
workers. Shared pages may be counted multiple times. The main per-trial JSON stores the merged
percentiles and per-client counters. It omits the histogram bins and redundant summary tables.

## ARM64 controls

The [extended comparison](matrix.md) holds source and binaries constant within the older build.
Across 24 closed-loop comparisons with the same Host routing, worker count and backend, `paced`
throughput relative to a hand-written `http::app` ranged from −4.08% to +6.15%. The median
difference was +0.46%. No throughput comparison crossed the −5% review threshold. Two median
p99 ratios crossed +10%, both on one epoll worker with 256 connections. In both cases, one of
the five individual round pairs exceeded +10%. Ratios of medians and counts of individual
excursions measure different things.

In the [six new pairs per size](matrix.md#paired-follow-up), the 4 KiB and 64 KiB p99 differences
were −2.33% and −0.30%. The throughput differences were −0.42% and +0.39%. None of the twelve pairs
crossed either review threshold. There is no repeatable regression in these samples. These trials
cannot rule out an occasional slow request.

With 32 connections and 64 KiB responses, nginx buffering raised median throughput from 22,344 to
69,179 requests/s on one worker and from 68,520 to 157,164 requests/s on four. All main results
leave buffering enabled. At a fixed arrival rate of 80,000 requests/s on four workers with 4 KiB
bodies, median p99 was 186 µs on `paced` epoll, 195 µs on `paced` io_uring, 187 µs on nginx and
307 µs on the Pingora proxy. All four sustained the target within the timing resolution.

## Protocol, upload and cache trials

A [separate load generator](../../gateway_profiles/traffic.go) drives nine workloads at controlled
rates. Each client warms every stream and verifies the number of TCP dials before and after
measurement. TLS 1.3 uses the repository test CA. HTTP/2 uses four connections with eight concurrent
streams each. Upload validation runs on the origin. The slow-reader trial includes the deliberate
client read delay. Persistent connections stay open for the full measurement. The plain control
in this table uses the same client and builds as the other feature trials.

### HTTP/2 latency

The first series exposed a tail-latency problem on both PACE backends. The HTTP/1 server set
`TCP_NODELAY` on its TCP transports. The [HTTP/2 server](../../../src/http2/http2.cpp) left the
default in place, so a small frame could delay a subsequent response until an acknowledgement
arrived. Commit `938ae31f` sets the option on accepted TCP connections, including TCP underneath TLS.
The regression checks read the option during request dispatch on both transports.

The [HTTP/2 recheck](profiles.md#http2-recheck) used the same four connections, eight streams per
connection and 4,000 scheduled requests/s. The driver, load generator, nginx and Pingora hashes
match. Only the server executable changed. Median service p99 fell from 41.41 to 2.50 ms on epoll and
from 45.19 to 2.59 ms on io_uring. Median scheduled p99 on io_uring fell from 852.48 to 4.32 ms
as the clients caught up. Its service p50 rose from 0.88 to 1.21 ms. The nginx and Pingora service
p99 values in the recheck were 2.02 and 2.52 ms. These two series ran sequentially. They show
the change at this offered rate. They do not measure maximum HTTP/2 throughput.

### Connection and cache behavior

With 512 long-lived connections, the median service p99 ranged from 1.14 to 1.43 ms across
the four front ends. All kept the same client connections. For the slow-reader profile, the
median service p99 ranged from 336 to 344 ms and includes intentional delays. Three rotations
can hide individual spikes. One upload trial on epoll had a p99 of 67.92 ms compared with a
2.39 ms median. One slow-reader trial on io_uring had a p99 of 745.70 ms compared with a
343.31 ms median. Both completed all requests. The raw observations alone do not identify
the cause. The macOS host was also in use, and a short functional check ran in the guest during
this series.

Only the forwarding workloads include Pingora. PACE caches static file contents in memory while
nginx `open_file_cache` retains file metadata and descriptors. Proxy caching compares PACE's
in-memory cache with nginx's file-backed cache, which can use the guest page cache. The hit rate
uses requests that reached the origins after warmup. Neither proxy fetched the object again during
measurement, so the observed hit rate was 100%. These cache workloads serve one object and
do not establish behavior for a large working set.

## Reproducing the tables

See the [four workloads](focused.json.gz), [paired trials](forwarding.json.gz),
[extended trials](trials.json.gz) and [feature trials](profiles.json.gz) for settings,
per-round records and hashes. Run these commands in a full checkout. Source archives omit benchmark
records. The HTML view runs offline after generation.

```sh
python3 scripts/report_paced_matrix.py --focused --check
python3 benchmarks/gateway_profiles/compare_forwarding.py --focused --check --output benchmarks/results/paced-1.3.0-linux
python3 scripts/report_paced_matrix.py --check
python3 scripts/report_paced_profiles.py --check
python3 scripts/report_paced_matrix.py --focused --html build/reports/paced-1.3.0.html
python3 scripts/report_paced_matrix.py --html build/reports/paced-1.3.0-arm64-controls.html
```
