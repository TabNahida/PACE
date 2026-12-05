# Baseline: v0.6.1

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| quic_transport | ok | 1.9 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 122.467 | 115.534 | 125.392 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,004.000 | 11,956.000 | 12,404.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 51.962 | 50.936 | 63.320 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 104.998 | 97.630 | 129.397 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,540.000 | 11,508.000 | 11,624.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
