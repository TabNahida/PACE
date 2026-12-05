# Baseline: source revision unavailable

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| quic_transport | ok | 2.2 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 133.946 | 117.718 | 138.232 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,652.000 | 12,640.000 | 12,848.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 47.904 | 45.998 | 56.531 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 77.675 | 72.812 | 94.236 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,280.000 | 12,224.000 | 12,360.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
