# Performance

[简体中文](README.zh.md) · [Documentation](../README.md)

Every number PACE publishes, with the method that produced it and the raw data behind it.

## Reports

| Report | What it measures | Latest |
|:--|:--|:--|
| [Resource profiles](resource-profiles.md) | CPU per operation, RSS, P50, P99 and throughput in four profiles | 1.2.0, macOS arm64 |
| [Runtime and networking hot paths](runtime.md) | Task, yield, post, timer, cancellation and readiness costs; routing; worker scaling | PACE 0.6.1, macOS arm64 |
| [TCP echo](tcp.md) | PACE, Asio, libuv, Tokio and Go on Linux, three C/C++ implementations on macOS | Linux `bb662d2a`, macOS `8dcf70cc` |
| [HTTP gateway](http-gateway.md) | Static files, caching and reverse proxying against nginx | [`bb662d2a` on Linux x86_64](comparisons.md#http-gateway) |
| [Protocols](protocols.md) | HTTP/1 response completion, WebSocket framing, HTTP/2 and HTTP/3 handler concurrency, QUIC throughput | Linux x86_64 and macOS arm64 |
| [External comparisons](comparisons.md) | TCP and WebSocket echo, HTTP/1.1–3, QUIC transport, TLS handshakes and the HTTP gateway | `bb662d2a`, Linux x86_64 |
| [History](history/README.md) | Earlier studies and the optimizations they led to | |

The 7 December Linux campaign added Rust, Go and Node.js servers alongside Boost.Beast and uWebSockets. The report gives medians and trial ranges for each peer and compares PACE with its 6 December rates on the same guest. The macOS TCP and coroutine results come from the 6 December Apple M6 run. [Linux campaign](../../benchmarks/results/external-peers-2026-12/README.md) · [macOS baseline](../../benchmarks/results/perf-2026-12-macos-arm64/README.md)

The [December CPU path measurements](../../benchmarks/results/cpu-paths-2026-12/README.md) compare the task
allocator, HTTP parsers and TLS and QUIC protection with their immediate parent on macOS arm64 and Linux x86_64.
The report includes raw trials, provider builds and a CPU scheduling prototype.

## The 1.0 baseline

PACE 0.6.1 was measured on 27 November 2026 as the anchor for the 1.0 work: each phase that rewrites a protocol or
the runtime is compared with it on the same machine. The complete record, with every suite and trial, is
[`benchmarks/results/baseline-0.6.1-macos-arm64/`](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md).

| Suite | Headline | Report |
|:--|:--|:--|
| Scheduler | `yield` 5.0 ns, `post` 7.4 ns, task spawn and completion 18.3 ns | [runtime](runtime.md#scheduler-components) |
| Cancellation | 250 ns p50 to cancel one wait, unchanged with 65,536 other registrations | [runtime](runtime.md#reactor-and-cancellation-latency) |
| TCP echo | 227,410 req/s, p50 31.7 µs (Asio 190,933; libuv 248,687) | [TCP](tcp.md) |
| WebSocket | 98,532 round trips/s with 64-byte messages, p50 9.2 µs | [record](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md) |
| HTTP/2 and HTTP/3 | 16 requests whose handlers each wait 10 ms: 24.6 ms (h2) and 25.6 ms (h3) with 8 handlers running concurrently, 188 ms with 1 | [record](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md) |

The original macOS run skipped the QUIC transport and nginx gateway suites. The
[Linux 0.6.1 baseline](../../benchmarks/results/baseline-0.6.1-linux-x86_64/README.md) includes both.
The [December transport study](../../benchmarks/results/quic-throughput-2026-12/README.md) rebuilds
0.6.1 for QUIC comparisons on both hosts and reruns the Linux gateway matrix.

## 1.0 against the baseline

PACE 1.0.0-rc.1 was measured against 0.6.1 on 5 December 2026 on both baseline hosts, with 0.6.1 rerun in the same
session by the same runner. The records keep every suite and trial, alternating reruns of each suite that changed,
and `perf` profiles of the Linux regressions:
[Linux x86_64](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/README.md) ·
[macOS arm64](../../benchmarks/results/release-1.0.0-rc.1-macos-arm64/README.md).
Values are same-session medians, 0.6.1 → 1.0.0-rc.1. The records call a change only when the trial ranges separate
and the medians differ by at least 3%.

| Suite | Linux x86_64 | macOS arm64 |
|:--|:--|:--|
| Scheduler | `yield` 20.0 → 22.4 ns, `post` 23.1 → 26.9 ns, task spawn and completion 46.0 → 31.8 ns | `yield` 4.7 → 4.6 ns, `post` 7.2 → 5.7 ns, task spawn and completion 18.0 → 11.1 ns |
| Cancellation | 780 → 799 ns p50 to cancel one wait; 1,010 → 1,015 ns with 65,536 other registrations | 250 → 250 ns, with or without 65,536 other registrations |
| TCP echo | 106,724 → 107,780 req/s, p50 54.1 → 53.5 µs | 237,351 → 237,246 req/s, p50 30.8 → 30.8 µs |
| WebSocket | 78,843 → 80,179 round trips/s with 64-byte messages | 104,715 → 105,082 round trips/s |
| HTTP/2 and HTTP/3 | 16 requests of 10 ms with 8 handlers: 20.9 → 20.9 ms (h2), 22.6 → 21.6 ms (h3) | 24.9 → 24.9 ms (h2), 26.3 → 25.6 ms (h3) |
| QUIC transport | Bulk 118.7 → 141.6 MiB/s; 64-byte round trip p99 114.4 → 84.8 µs | Bulk 220.6 → 235.6 MiB/s; 64-byte round trip p50 53.5 → 61.3 µs |
| HTTP gateway against nginx 1.26.3, one worker | Static files: 25,527 req/s on epoll and 36,095 on io_uring, nginx 32,370. Uncached proxy: 17,902 and 26,287, nginx 31,205. Cached proxy: 45,544 and 62,683, nginx 26,413 | Not measured (Linux only) |

TCP echo, WebSocket, HTTP/2 and HTTP/3 concurrency, worker scaling and cancellation are within noise of 0.6.1 on
both hosts. HTTP/1 over TLS completes requests 38–69% sooner with PACE's own TLS. These are the losses:

- **Gateway.** In nine alternating rounds on Linux, the rc.1 epoll frontend served the cached proxy 19% slower than
  0.6.1 with 22% more CPU per request, and static files 7% slower with 8% more CPU. The uncached proxy was at
  parity. After rc.1, fresh cache hits stopped going through the streaming proxy path. In pinned paired runs the
  cached proxy then used 7–11% more CPU per request than 0.6.1, against 10–15% for rc.1 in the same runs. The rest
  was HTTP/1 serving itself, about 25% more CPU per request for a plain handler: the request moved through every
  handler layer and the server read the clock eight to ten times per request. With both fixed, plain handlers,
  static files and the cached proxy execute at most 1% more instructions per request than 0.6.1, and used
  0.93–1.08 of its CPU in rotated rounds.
  [Cache-hit fix](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/README.md#after-the-gateway-cache-hit-fix) ·
  [HTTP/1 fix](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/after-http1-fix/README.md)
- **Reactor turns on Linux.** `yield`, `post` and zero-length timers cost 6–12% more per operation in paired rounds;
  each turn now also checks the socket completion queue. On macOS `post` is 21% faster and `yield` unchanged.
- **Tasks created outside a reactor** cost 5–13% more on both hosts, the price of the frame pool that makes spawning
  on a reactor 31–39% cheaper.
- **QUIC on macOS.** PACE's 64-byte round-trip p50 stays at 61.3 µs against 53.5 µs for ngtcp2, as in
  the December transport study. Its peak RSS is 35% higher on macOS and 5–7% higher on Linux.

Two probes changed with the frozen API in ways that skewed the comparison and were fixed before the reruns: the
WebSocket probe copied every echoed payload, and the QUIC probe loaded the platform trust store.

## How numbers are made

- **Same machine, same run, same method.** A comparison with another library is only published when both were
  measured on one machine, in one session, with the same clients and settings.
- **Everything is kept.** Each report links to its raw data: every trial, the environment, the build and the exact
  commands. No trial is dropped from a completed session.
- **Medians with their spread.** Tables show the median across trials with the observed minimum and maximum.
  Latency percentiles are per trial, then the median of those.
- **No numbers from CI.** Shared CI runners check correctness and portability; their timings are too noisy to rank
  anything.
- **Losses are reported.** Where another library is faster, the report says so.
- **The README figures are generated.** `scripts/render_readme_figures.py` reads the macOS baseline for the headline cards
  and the Linux campaign for the TCP echo and protocol comparisons. Each chart gives its build, host and date.
  CI checks the figures against those records.

## Run the measurements

```sh
xmake f -c -m release -o build/baseline --tls=y --dns=y --quic=y --http2=y --http3=y \
    --benchmarks=y --components=y --scaling=y --protocol_benchmarks=y --tests=n --examples=n -y
xmake -y
python3 scripts/run_baseline.py --source . --build-dir build/baseline \
    --output benchmarks/results/<name> --label "<host description>" --repeats 5
```

The [Baseline workflow](../../.github/workflows/baseline.yml) runs the same suites on Linux x86_64, Linux arm64 and
macOS runners on demand, to check that they still run, not to publish their timings.
[Benchmark programs and runners](../../benchmarks/README.md)

## See also

- [Execution model](../explanation/execution-model.md)
- [Architecture](../explanation/architecture.md)
