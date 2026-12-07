# TCP echo

[简体中文](tcp.zh.md) · [Performance](README.md)

## December 2026 · Linux epoll and macOS

### Linux x86-64 · epoll

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/readme/tcp-echo-dark.svg">
  <img src="../assets/readme/tcp-echo-light.svg" alt="Linux epoll TCP echo throughput and p50 and p99 latency for PACE bb662d2a, Asio, libuv, Tokio and Go" width="100%">
</picture>

On 7 December, PACE `bb662d2a`, standalone Asio 1.34.2, libuv 1.52.1, Tokio 1.54.1 and Go 1.24.4 ran in rotation on the Debian 13 Xeon E5-2683 v4 guest. One server CPU, eight persistent connections, 64-byte messages, one request in flight per connection. A blocking C++ client thread per connection ran 500 warm-up and 5,000 timed exchanges and compared every byte, including a connection and message sequence.

| Implementation | Trials | Round trips/s | p50 (µs) | p99 (µs) |
| :-- | --: | --: | --: | --: |
| PACE | 9 | **109,550** [106,818–110,626] | 71.86 [71.42–74.03] | **86.10** [83.28–97.77] |
| Asio | 9 | 103,792 [98,069–104,671] | 75.85 [75.44–80.60] | 92.78 [88.36–133.58] |
| libuv | 9 | 92,067 [88,339–93,908] | **70.07** [61.77–70.78] | 146.80 [139.10–150.77] |
| Tokio | 9 | 107,577 [104,705–110,582] | 72.80 [71.25–75.36] | 87.28 [83.49–99.36] |
| Go | 9 | 86,735 [81,995–88,447] | 78.11 [77.34–78.91] | 152.21 [151.40–160.76] |

Cells give medians [minimum–maximum]. Latencies are medians of per-trial percentiles. [Linux trials](../../benchmarks/results/external-peers-2026-12/raw/tcp/trials.jsonl)

### macOS arm64

On 6 December, PACE `8dcf70cc`, Asio and libuv ran five trials each on the Apple M6 with the same connection count, payload size, warm-up and iterations.

On the Apple M6, libuv's median was 1.1% above PACE's, with overlapping throughput ranges. PACE served
9.0% more requests/s than in the rc.1 record on the same Mac (237,246 req/s).
[macOS record](../../benchmarks/results/perf-2026-12-macos-arm64/README.md) · [Echo trials](../../benchmarks/results/perf-2026-12-macos-arm64/tcp-echo/raw.jsonl)

| Library | Requests/s | p50 (µs) | p99 (µs) |
|:--|--:|--:|--:|
| PACE | 258,567 [257,456–260,176] | 28.21 [28.12–28.29] | 72.96 [70.00–73.54] |
| Asio | 199,545 [198,824–200,244] | 37.96 [37.62–38.33] | 78.42 [77.50–80.62] |
| libuv | 261,433 [259,359–262,317] | 28.17 [27.92–28.38] | 71.46 [71.08–73.12] |

## PACE 0.6.1 · macOS arm64

One server thread, 8 persistent loopback connections, 64-byte messages, one request in flight per connection;
5,000 measured and 500 warm-up requests per connection in each of 5 trials per library. TCP_NODELAY for all.
Asio 1.34.2, libuv 1.52.1. Apple M6, macOS 27.2, Apple clang 21.0.0, 27 November 2026.

| Library | Requests/s | Trial min–max | p50 µs | p95 µs | p99 µs | Peak process MiB |
|:--|--:|--:|--:|--:|--:|--:|
| PACE | 227,410 | 224,496–229,171 | 31.71 | 60.38 | 86.75 | 6.53 |
| Asio | 190,933 | 188,009–192,276 | 39.29 | 68.00 | 90.79 | 6.45 |
| libuv | 248,687 | 246,947–250,917 | 29.12 | 55.79 | 80.50 | 6.42 |

On this machine libuv is ahead of PACE by 9% in throughput and has lower latency at every percentile; PACE is ahead
of Asio by 19%. Peak memory is the whole process (server, clients and stored latency samples) and differs by
about 0.1 MiB. [Summary](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/summary.md) ·
[every trial](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/raw.jsonl) ·
[environment](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/environment.json)

## PACE 0.5.0 · Linux x86_64

![TCP throughput and latency on Linux, PACE 0.5.0](assets/readme-performance.svg)

One server thread, 32 persistent loopback connections, 64-byte messages, one request in flight per connection;
60,000 measured and 5,000 warm-up requests per connection in each of 10 rotating trials per library, 57.6 million
validated round trips in total. Asio 1.34.2, libuv 1.52.1, GCC 13.3.0. Intel Core Ultra 7 270K Plus (24 logical
CPUs), Linux on WSL2 with a shared host, 3 November 2026.

| Library | Requests/s | Trial min–max | p50 µs | p95 µs | p99 µs | Peak process MiB |
|:--|--:|--:|--:|--:|--:|--:|
| PACE | 329,097 | 319,851–333,075 | 79.78 | 162.68 | 200.89 | 21.37 |
| Asio | 315,704 | 308,084–319,800 | 96.79 | 123.02 | 167.79 | 20.94 |
| libuv | 302,783 | 296,177–307,197 | 94.06 | 182.69 | 215.17 | 19.25 |

PACE's throughput was 4.2% above Asio and 8.7% above libuv, and its p50 17.6% and 15.2% lower. Asio had the better
p95 and p99, and PACE the highest peak memory. [Every trial, environment and commands](../../benchmarks/results/linux-release-0.5.0/tcp/report.json)

## Reading these numbers

- Table values are medians across trials. Latency columns are the median of each trial's percentile, not
  percentiles pooled over all requests. Min–max is the observed spread across trials, not a confidence interval.
- Compare libraries within the same run. Host, build and connection count are given for each measurement.
- A loopback echo with one request in flight measures per-request overhead in the library and the kernel. It does
  not predict throughput over a real network, with pipelining, or under overload.

## Reproduce

```sh
xmake f -c -m release -o build/bench --benchmarks=y --tests=n --examples=n -y
xmake -y
python3 scripts/run_benchmarks.py --executable build/bench/<plat>/<arch>/release/pace_bench --require-all \
    --repeats 5 --clients 8 --requests 5000 --warmup 500 --bytes 64 --label "<host>" --output <directory>
```

`scripts/run_baseline.py` runs this together with every other suite. [Benchmark methodology](../../benchmarks/README.md)

## See also

- [Runtime hot paths](runtime.md)
- [Earlier TCP studies](history/README.md)
