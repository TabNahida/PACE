# Baseline: v0.6.1-dirty

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| quic_transport | ok | 1.1 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 225.164 | 223.703 | 225.493 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 8,592.000 | 8,512.000 | 8,672.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 53.209 | 52.375 | 53.583 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 76.542 | 75.584 | 80.125 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 7,760.000 | 7,696.000 | 7,776.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
