# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.9 |  |
| udp_throughput | ok | 1.4 |  |
| relay_throughput | ok | 0.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 363.484 | 363.484 | 363.484 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 1,031.000 | 1,031.000 | 1,031.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 74,098.400 | 74,098.400 | 74,098.400 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 55.944 | 55.944 | 55.944 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,536.000 | 12,536.000 | 12,536.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 57.821 | 57.821 | 57.821 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 76.977 | 76.977 | 76.977 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,116.000 | 12,116.000 | 12,116.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 166.354 | 166.354 | 166.354 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 420.022 | 420.022 | 420.022 | 1 |
| udp-throughput | udp-offload | mib_per_s | 994.495 | 994.495 | 994.495 | 1 |
| relay-throughput | relay-copy | mib_per_s | 512.370 | 512.370 | 512.370 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,015.830 | 1,015.830 | 1,015.830 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
