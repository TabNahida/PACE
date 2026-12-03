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
| net-hotpaths | poll-dense | ns_per_operation | 366.297 | 366.297 | 366.297 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 984.000 | 984.000 | 984.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 76,269.000 | 76,269.000 | 76,269.000 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 56.192 | 56.192 | 56.192 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,492.000 | 12,492.000 | 12,492.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 65.682 | 65.682 | 65.682 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 88.780 | 88.780 | 88.780 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,972.000 | 11,972.000 | 11,972.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 172.892 | 172.892 | 172.892 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 428.264 | 428.264 | 428.264 | 1 |
| udp-throughput | udp-offload | mib_per_s | 969.015 | 969.015 | 969.015 | 1 |
| relay-throughput | relay-copy | mib_per_s | 536.247 | 536.247 | 536.247 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,011.480 | 1,011.480 | 1,011.480 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
