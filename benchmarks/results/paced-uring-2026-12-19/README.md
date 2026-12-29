# Why the io_uring advantage shrinks at four workers

The earlier [Linux comparison](../paced-linux-2026-12-19/README.md) put 32
persistent clients behind a single load generator. With four workers the
client was close to a full vCPU. This follow-up uses **two** client processes,
with 16 or 64 connections each. Both use the same validated 4 KiB HTTP/1.1
response and `Host: localhost`. Each client keeps one request outstanding per
connection.

## Batch size

The [instrumented build](candidates/profile.patch) counts positive returns
from `io_uring_submit` at the poller wait boundary and the number of SQEs
reported by those returns. Immediately before calling the blocking wait helper
it also checks whether the completion queue already contains an event.

| Workers | Connections | Mean connections/worker | SQEs per positive submission | Empty CQ at wait check | epoll req/s | io_uring req/s |
|--:|--:|--:|--:|--:|--:|--:|
| 1 | 32 | 32 | 30.37 | 0.43% | 137,525 | 155,164 |
| 4 | 32 | 8 | 4.93 | 12.96% | 267,430 | 262,530 |
| 4 | 128 | 32 | 19.45 | 1.87% | 411,692 | 429,743 |

[Three rotated two-second trials per case](explore.json). The throughput
columns are medians from uninstrumented executables. Ring counts come from
separate instrumented executions with the same workload. Counters include
startup, warmup and shutdown. The four columns of each raw `rings` row are
positive submissions, SQEs, wait checks and empty checks. An empty check does
not establish that the thread slept. Concurrent completions may arrive before
the wait enters the kernel.

Each worker has its own ring. With only eight connections on average, the
reactor can amortize its submission and completion handling over fewer
operations. The TCP completion path suspends for socket operations that the
readiness path can sometimes complete immediately. More connections per
worker restored much of the batch size and the throughput advantage. Worker
assignment via SO_REUSEPORT, guest scheduling and the origins can also affect
the outcome. At 128 connections some client processes exceeded 90% of a
vCPU. The exact crossover is workload-dependent.

## Changes tested

[The paired comparison](paired.json) used five rotating four-second samples
per entry. The baseline is `740750be`. The candidate includes the new
observability wiring with monitoring disabled and the exact-site index,
before adding duration histograms to the optional exporter. Canonical
DNS and IPv4 authorities can match a validated site directly. Ports,
mixed case, trailing dots, IPv6 and wildcard lookups still use the parser.
TLS certificate coverage remains a separate check.

| Workers × connections | epoll before → after | io_uring before → after | io_uring CPU µs/req before → after |
|:--|--:|--:|--:|
| 1 × 32 | 140,653 → 142,983 | 158,540 → 164,801 | 6.29 → 6.05 |
| 4 × 32 | 260,335 → 267,235 | 261,155 → 261,904 | 13.29 → 12.88 |
| 4 × 128 | 409,112 → 423,061 | 438,456 → 443,837 | 9.06 → 8.93 |

The four-worker, 32-connection io_uring change is within run-to-run variation.
On the baseline, which backend led at 32 connections changed between runs.
At 128 connections io_uring led in all five candidate pairs. Size the worker
pool against the number of simultaneous requests. Compare both backends when
the expected concurrency per worker is low.

Experiments were applied individually in disposable build trees. The
[initial sweep](explore.json) tested combined submit/wait, receive polling
first, and readiness mode. A [second sweep](explore2.json) tested batch CQ
draining and using the ordinary send path for selected operations. Host
build activity overlapped part of its 128-connection set, so do not use
those samples to estimate gains. A [third sweep](explore3.json) skipped
redundant waits on a nonempty CQ, disabled cooperative task running, or
ended a reap pass on the first empty CQ after processing completions.
Disabling cooperative task running regressed the four-worker cases.

[Five alternating pairs](check.json) on the pre-batching executable retested the
early-stop change. At 4 × 32 the median moved from 264,256 to 265,854 req/s
(+0.6%). At 4 × 128 it moved from 452,361 to 447,761 (−1.0%). At 1 × 32 it
moved from 162,127 to 162,337 (+0.1%). The direction changed with the load.
The production io_uring poller retains its existing behavior.

## Observability cost

The [initial run](overhead.json) identified an expensive log writer. The
thread woke on each submission and immediately flushed whatever was queued.
With one worker at 32 connections the median dropped from 157,695 req/s
with monitoring off to 118,413 with metrics and logging. The updated writer
coalesces entries for up to 10 ms, wakes at 64 records with the default queue,
and formats JSON into a reusable buffer. Shutdown drains pending entries.

[Three rotated three-second samples per cell](logging.json), io_uring, median
req/s. Both log columns include metrics. The writer and admin threads share
the frontend CPU mask with workers, including the single vCPU in the first row.

| Workers × connections | Off | Metrics | Immediate log | Batched log | Batched vs immediate |
|:--|--:|--:|--:|--:|--:|
| 1 × 32 | 162,335 | 154,633 | 117,647 | 148,868 | +26.5% |
| 4 × 32 | 264,741 | 263,116 | 244,795 | 250,649 | +2.4% |

The remaining cost of metrics plus logging against the disabled configuration
was 8.3% and 5.3% respectively. Four-worker CPU time with logging fell from
14.57 to 13.75 µs/req. The batched runs wrote 3,603,323 lines, including
warmups and unmatched-host probes, with zero reported drops or write failures.
The runner scrapes once after timing and counts lines after graceful shutdown.
Logging uses a regular guest file with buffered writes and flushes, without
fsync. These timings exclude the final drain and do not measure durable writes.

## Reproduction

Use a checkout with `paced` and the [archived scripts](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/paced-uring-2026-12-19/README.md) for these commands.

Ubuntu 26.04.1 ARM64, Linux 7.0.0-38-generic, Lima guest with 10 vCPUs and
6 GiB RAM on Apple M6. GCC 15.2, xmake 3.0.7, C++20 release throughput
profile, liburing 2.12, toml++ 3.4.0. Follow the [Linux build instructions](../paced-linux-2026-12-19/README.md#reproduce)
for the three C++ targets, **without** applying that report's historical
snapshot patch. Save the original paced from `740750be` as `/tmp/base` and
the current executable as `/tmp/new`. Run from the repository root.

```sh
report=benchmarks/results/paced-uring-2026-12-19
python3 "$report/run.py" --variants epoll-base=/tmp/base base=/tmp/base \
    epoll-new=/tmp/new new=/tmp/new --cases 4x32 1x32 4x128 \
    --seconds 4 --repeats 5 --output repeat.json
python3 "$report/run.py" --variants new=/tmp/new new-metrics=/tmp/new \
    immediate-log=/tmp/immediate batched-log=/tmp/new --cases 4x32 1x32 \
    --seconds 3 --repeats 3 --output repeat-logging.json
python3 "$report/summarize.py" "$PWD/repeat.json" "$PWD/repeat-logging.json"
```

Before running the logging comparison, build `/tmp/immediate` by applying
[immediate.patch](immediate.patch) to a separate copy of the current source
with `git apply --unidiff-zero` and rebuilding paced. The current executable
includes histograms and batching. Repeating the backend comparison with it
measures the current code with both outputs disabled.

For an experimental variant, in a fresh checkout of the corresponding source,
use `git apply --unidiff-zero` with the desired [candidate patch](candidates),
then `xmake build -r -j5 paced`. These patches are isolated probes. Each JSON
file records the variants in rotation order under `binary_sha256`. Use the
variant names verbatim with `--variants`. The readiness variant uses the base
binary and changes the runtime setting. Run [summarize.py](summarize.py)
without arguments to validate the saved runs and display their medians.

The [runner](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/paced-uring-2026-12-19/run.py) fixes frontend affinity to vCPU 0 or 0–3, two epoll
origins to 4–5 and 6–7 and the clients to 8 and 9. Timing starts after 200
warmups per connection and includes the last response on both clients.
CPU time sums deltas for all frontend threads. The runner checks the serving
descriptors, status, framing, payload, negative Host probe, and total requests
across both origins. Different client latency distributions remain separate.
The short runs and shared host make these engineering diagnostics, not a
production capacity guarantee.
