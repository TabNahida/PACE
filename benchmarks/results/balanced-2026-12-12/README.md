# Balanced resource profile on macOS arm64

Balanced keeps the throughput frame cache and reduces memory held by connections and ports. It suits
a service with many open connections and recurring bursts. The default remains throughput. For the
specific budgets, see the [profile reference](../../../docs/reference/runtime/io-context.md#resource-profiles).

## Measurements

The [eight-round run](four-profiles.json) covered all four profiles and eight probes in fresh processes.
Values below are medians. RSS includes both endpoints on a single reactor.

| Metric | throughput | balanced | low-memory | low-power |
|---|---:|---:|---:|---:|
| Frame cache retained, KiB | 128 | 128 | 32 | 128 |
| Child task, ns per operation | 20.65 | 21.16 | 35.31 | 10.17 |
| UDP peak RSS, MiB | 66.12 | 2.06 | 2.05 | 66.12 |
| HTTP/2 RSS after bulk, MiB | 71.62 | 56.27 | 56.20 | 71.75 |
| TLS stream record storage after copied reads, KiB | 2,080.62 | 0 | 0 | 2,080.62 |
| TLS RSS, MiB | 13.80 | 11.84 | 11.85 | 13.83 |
| TLS echoes/s | 77,199 | 74,873 | 76,801 | 76,663 |
| WebSocket send capacity after one small frame, KiB | 5,625.75 | 5,625.75 | 6.56 | 5,625.75 |
| WebSocket send capacity after four small frames, KiB | 5,625.75 | 6.56 | 6.56 | 5,625.75 |
| WebSocket echoes/s | 85,756 | 90,005 | 90,595 | 89,927 |
| DNS client send calls for 64 queued queries | 64 | 16 | 64 | 8 |
| Extra HTTP/1 blocking polls over eight idle periods | 8 | 8 | 8 | 0 |

The TLS probe uses the copying API on 64 verified TLS 1.3 pairs. Zero stream record storage means that
the 128 endpoints returned their buffers. Thread-local spares and other session storage still occupy memory.
A protocol holding a borrowed view can retain its buffer. On WebSocket, sending one small message after
a large message leaves the balanced buffer ready to reuse. Four small messages release it. Server payload
capacity across 96 connections also fell from 5,625 to 6 KiB. The allocator kept pages resident, so the
drop in live capacity did not produce an equally large RSS drop.

## Timing variability

HTTP/2 timings varied during the eight-round run. The median of the per-run p99s rose from 566 µs in
throughput to 1,081 µs in balanced. The [24-round repeat](balanced-repeat.json) ran just HTTP/2 and UDP
with the same binaries. It produced the following medians.

| Metric | throughput | balanced | low-memory | low-power |
|---|---:|---:|---:|---:|
| HTTP/2 RSS after bulk, MiB | 71.36 | 56.26 | 56.28 | 71.45 |
| HTTP/2 small echoes/s | 39,552 | 39,183 | 38,547 | 39,063 |
| HTTP/2 p99, µs | 579.27 | 609.21 | 577.31 | 586.21 |
| HTTP/2 bulk payload, MiB/s | 1,268 | 1,258 | 1,214 | 1,270 |
| UDP peak RSS, MiB | 66.12 | 2.02 | 2.02 | 66.12 |
| UDP packets/s | 98,193 | 160,841 | 156,518 | 98,215 |

On the repeat, balanced used about 21% less HTTP/2 memory after bulk transfers, with 0.9% fewer small
echoes per second and a 5.2% higher p99 than throughput. The RSS difference persisted across runs.
Timing and ranking varied, including among profiles sharing the same frame allocation path.
Measure tail latency on the target workload before changing the default. No device energy measurements
were taken.

## Reproduction

The implementation and probes are in `dd33bb89` and `7046946d`. The measurements preceded a type
clarification for the DNS byte limit and a declaration split in the TLS probe. Both probes passed a rerun.
The machine used Apple M6, macOS 27.2.1 arm64, Apple Clang 21.0.0, C++20 release, OpenSSL and kqueue. Only the DNS and
HTTP/1 counter probes enabled stage profiling. Follow the [build and run instructions](../../components.md#network-and-cross-worker-measurements).
To repeat the focused comparison, select `--probes h2 udp --rounds 24`. Each file contains executable
hashes, per-process observations and medians. Executable paths have been shortened to filenames.

Separate regression tests fill two QUIC port caches and retire 32 concurrent HTTP/3 streams. They check
cache bounds and subsequent reuse. Linux receive batching and production QUIC throughput need measurements
on Linux.
