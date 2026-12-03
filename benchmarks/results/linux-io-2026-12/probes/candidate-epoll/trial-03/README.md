# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.8 |  |
| udp_throughput | ok | 1.0 |  |
| relay_throughput | ok | 0.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 145.531 | 145.531 | 145.531 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 755.000 | 755.000 | 755.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 69,481.900 | 69,481.900 | 69,481.900 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 69.166 | 69.166 | 69.166 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,136.000 | 13,136.000 | 13,136.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 58.605 | 58.605 | 58.605 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 90.068 | 90.068 | 90.068 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,088.000 | 13,088.000 | 13,088.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 270.416 | 270.416 | 270.416 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 420.391 | 420.391 | 420.391 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,526.550 | 1,526.550 | 1,526.550 | 1 |
| relay-throughput | relay-copy | mib_per_s | 723.769 | 723.769 | 723.769 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,012.820 | 1,012.820 | 1,012.820 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
