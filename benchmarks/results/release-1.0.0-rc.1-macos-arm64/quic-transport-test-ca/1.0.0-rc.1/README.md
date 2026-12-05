# Baseline: v1.0.0-rc.1-5-ge9c029cf

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| quic_transport | ok | 1.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 236.185 | 221.042 | 237.590 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 11,328.000 | 11,232.000 | 11,360.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 61.334 | 61.333 | 61.334 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 75.500 | 74.375 | 146.125 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 10,464.000 | 10,400.000 | 10,496.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
