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
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 132.444 | 130.776 | 133.485 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,692.000 | 12,488.000 | 12,876.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 47.812 | 41.940 | 48.314 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 77.630 | 67.482 | 93.860 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,296.000 | 12,248.000 | 12,376.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
