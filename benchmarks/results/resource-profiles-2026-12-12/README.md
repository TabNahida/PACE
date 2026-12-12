# Network resource profiles on macOS arm64

On this host, the clearest benefits came from reducing the storage held by queued UDP packets and reusing
cleartext HTTP/2 read buffers. Low power eliminated one unnecessary HTTP/1 timer check per idle interval.
The cross-worker test showed fewer requests to wake the poller, with no reduction in measured OS interrupt
wakeups.

## Same profile before and after the network changes

The table shows medians of 14 trials per cell. RSS covers the whole process, including both loopback endpoints.
The HTTP/2 measurements keep all 96 connections open.

| Workload | Profile | Before | After |
|---|---|---:|---:|
| UDP, capacity held by 1,024 packets of 64 bytes each | low-memory | 64 MiB | 64 KiB |
| UDP, peak RSS | low-memory | 66.12 MiB | 2.00 MiB |
| HTTP/2, RSS after small echoes | throughput | 28.47 MiB | 16.72 MiB |
| HTTP/2, RSS after small echoes | low-memory | 28.49 MiB | 13.70 MiB |
| HTTP/2, RSS after large echoes | low-memory | 72.27 MiB | 56.04 MiB |
| HTTP/2, small echoes/s | low-memory | 41,592 | 43,510 |
| HTTP/2, small echo p99 | low-memory | 550.54 µs | 513.17 µs |
| HTTP/2, bidirectional bulk payload | low-memory | 1,346 MiB/s | 1,357 MiB/s |
| HTTP/1, extra blocking polls across eight 70 ms windows | low-power | 8 | 0 |
| HTTP/1, consecutive requests/s with instrumentation | low-power | 28,644 | 28,797 |

On all profiles the HTTP/2 driver now allocates its input on demand and avoids clearing 64 KiB per endpoint.
In throughput mode it keeps that buffer per connection. Low memory also returns it to a thread-local spare.
This difference was especially visible after the bulk phase. UDP compaction can cost a copy, so the retention
test describes applications that keep small packets alive. It says little about applications that consume each
packet immediately or supply their own receive buffers.

## Comparing the three profiles in the updated build

| Metric | throughput | low-memory | low-power |
|---|---:|---:|---:|
| UDP peak RSS, MiB | 66.11 | 2.00 | 66.11 |
| HTTP/2 RSS after bulk, MiB | 71.87 | 56.04 | 71.86 |
| HTTP/2 small echoes/s | 42,849 | 43,510 | 42,618 |
| HTTP/2 small echo p99, µs | 529.12 | 513.17 | 522.15 |
| HTTP/1 extra blocking polls | 8 | 8 | 0 |
| Inbox wake requests per 262,400 callbacks | 11,274.5 | 11,430.5 | 7,954.5 |
| Process interrupt wakeups | 128 | 128 | 128 |
| Process CPU time, ms | 109.09 | 109.25 | 111.17 |
| Cross-worker one-way p99, µs | 20.62 | 20.31 | 19.62 |

Low power requested about 29% fewer inbox wakes than throughput. That inbox policy was already present
in the baseline. CPU times varied widely and the interrupt counter stayed at 128 in every run. This test
does not establish a device energy saving. The HTTP/1 result counts returns to the event loop separately.

Timing differences need replication. For example, the UDP throughput profile's median p99 rose from 22.79
to 28.58 µs in the mixed runs. In a separate [35-round UDP repeat](udp-tail.json), it fell from 19.33 to
17.54 µs and packet rates were 96,857 and 96,821 per second. The direction did not repeat. Keep these
timings out of shared CI thresholds.

## Reproduction and data

Measured on 2026-12-12 with Apple M6, macOS 27.2.1 arm64, Apple Clang 21.0.0, C++20 release, OpenSSL and
the automatic kqueue backend. Only the HTTP/1 timer probe enabled stage profiling. The probes ran sequentially
in fresh processes with rotating profile order and alternating build order. For the definitions and commands,
see [network and cross-worker measurements](../../components.md#network-and-cross-worker-measurements).

The baseline is `3104d27a`, the first 1.2 implementation with selectable profiles. Copy the same
`benchmarks/profile_*.cpp`, `benchmarks/profile_probe.hpp` and `xmake/benchmarks.lua` from `665598b2` into a clean baseline
checkout for a paired run. The [first run](initial.json) measured the network changes before naming cleanup.
The [confirmation run](confirmed.json) measured the implementation in `e5c5bbe4`. Each file includes seven
rounds, executable hashes, individual observations and per-run medians. Executable paths are shortened to
filenames. The tables pool the raw observations from both runs and take the median of each metric, including
the per-process p99 values. The separate UDP repeat is excluded from the tables.
