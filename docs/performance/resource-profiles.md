# PACE 1.2.0 resource profile matrix

[简体中文](resource-profiles.zh.md) · [Performance](README.md) · [Choose a profile](../tutorial/18-resource-profiles.md)

The default `throughput` policy keeps reusable storage for sustained traffic. It did not consistently deliver the highest throughput here. Keeping a separate 64 KiB window alive for each 64-byte UDP result costs allocation and initialization time. The other profiles compact the results. In the retained-packet test, `throughput` used about twice as much CPU time per packet as `low-memory` and completed fewer packets per second.

Start with `balanced` for mixed traffic. For memory pressure after a burst, try `low-memory`. For pipelined DNS, try `low-cpu`. Short TLS and HTTP echoes show little separation. Check p99 and repeat at your own concurrency before choosing based on a small difference.

## Measurements

Each row reports medians over 12 fresh processes. CPU time per operation includes both peers and checks. RSS covers the whole process. P50 and P99 are wall-clock round trips. Throughput counts completed operations per second. Compare profiles within one workload.

### UDP · retain 1,024 packets of 64 B

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 9.038 | 66.11 | 8.52 | 25.71 | 100,396 |
| `balanced` | 5.143 | 2.01 | 5.88 | 18.33 | 153,930 |
| `low-memory` | 4.528 | 1.99 | 5.38 | 12.62 | 176,138 |
| `low-cpu` | 4.600 | 1.99 | 5.38 | 13.19 | 171,872 |

### DNS over TCP · 64 queries per batch

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 1.761 | 6.25 | 121.21 | 227.31 | 380,626 |
| `balanced` | 1.459 | 6.28 | 102.27 | 152.83 | 441,610 |
| `low-memory` | 1.811 | 6.25 | 122.50 | 205.88 | 379,697 |
| `low-cpu` | 0.894 | 6.30 | 55.33 | 132.81 | 647,138 |

### HTTP/1.1 · keep-alive

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 7.559 | 5.98 | 10.75 | 30.23 | 87,219 |
| `balanced` | 7.874 | 5.97 | 11.00 | 32.04 | 82,826 |
| `low-memory` | 7.432 | 5.98 | 10.75 | 27.33 | 88,430 |
| `low-cpu` | 7.819 | 5.97 | 11.08 | 35.33 | 82,273 |

### HTTP/2 · 64 B, 16 concurrent echoes

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 21.567 | 16.65 | 333.92 | 598.58 | 39,497 |
| `balanced` | 21.150 | 13.64 | 329.38 | 548.33 | 40,506 |
| `low-memory` | 20.966 | 13.65 | 326.85 | 546.29 | 41,345 |
| `low-cpu` | 21.051 | 16.68 | 329.08 | 573.92 | 40,190 |

### TLS 1.3 · 1,024 B echo

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 8.853 | 13.82 | 12.29 | 29.04 | 76,055 |
| `balanced` | 8.806 | 11.82 | 12.33 | 27.79 | 76,903 |
| `low-memory` | 8.806 | 11.83 | 12.29 | 28.00 | 76,865 |
| `low-cpu` | 8.888 | 13.83 | 12.29 | 28.52 | 76,277 |

### WebSocket · 64 B after a burst

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 7.135 | 32.06 | 10.58 | 28.08 | 88,485 |
| `balanced` | 7.137 | 31.31 | 10.56 | 28.27 | 88,341 |
| `low-memory` | 7.064 | 6.91 | 10.50 | 25.08 | 89,515 |
| `low-cpu` | 7.136 | 32.06 | 10.50 | 26.54 | 89,205 |

### WebSocket · repeated 60,000 B echoes

| Profile | CPU µs/op | RSS MiB | P50 µs | P99 µs | Ops/s |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 22.904 | 32.17 | 25.00 | 62.94 | 34,263 |
| `balanced` | 23.016 | 35.23 | 25.29 | 60.27 | 34,069 |
| `low-memory` | 22.411 | 6.94 | 23.62 | 49.87 | 36,800 |
| `low-cpu` | 22.440 | 32.17 | 24.65 | 52.31 | 36,049 |

## Idle and post-burst RSS

| Workload, MiB | throughput | balanced | low-memory | low-cpu |
|:--|--:|--:|--:|--:|
| 128 waiting UDP sockets | 10.20 | 10.20 | 2.25 | 2.25 |
| 96 HTTP/2 pairs after 130 KiB + 7 B | 71.36 | 56.78 | 15.66 | 71.57 |
| 96 WebSocket pairs after 60,000 B | 32.06 | 31.31 | 6.91 | 32.06 |

## Reproduce the matrix

Apple M6, macOS 27.2.1 arm64, kqueue, Apple Clang 21, OpenSSL, C++20 release. Profile order rotates. UDP uses peak RSS. HTTP/2 samples after warming each pair and WebSocket after four recovery messages or the repeated large phase. Other rows sample after the measured phase. DNS latency starts when each lookup runs. The runner reports medians of per-process percentiles. The tests use one local reactor and no CPU quota. Absolute figures depend on scheduling, the allocator and the operating system.

```sh
xmake f -c -m release --components=y --http1=y --http2=y --tls=y --dns=y --websocket=y --profiling=n --sanitizers=n -y
xmake -y
python3 scripts/compare_resource_profiles.py --bin-dir build/macosx/arm64/release \
  --probes udp udp_parked http1 h2 tls websocket dns_cpu --rounds 12 \
  --output build/matrix.json
```

Run at the repository root and adjust the binary directory for the host. [Raw samples](../../benchmarks/results/profiles-1.2.0/matrix.json) · [Workloads and counters](../../benchmarks/components.md#resource-profiles) · [Cache and allocation trade-offs](../../benchmarks/results/low-cpu-2026-12-12/README.md)
