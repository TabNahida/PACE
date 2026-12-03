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
| relay_throughput | ok | 0.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 359.125 | 359.125 | 359.125 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 946.000 | 946.000 | 946.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 87,140.900 | 87,140.900 | 87,140.900 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 56.829 | 56.829 | 56.829 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,324.000 | 12,324.000 | 12,324.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 62.404 | 62.404 | 62.404 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 89.667 | 89.667 | 89.667 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,028.000 | 12,028.000 | 12,028.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 169.907 | 169.907 | 169.907 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 422.869 | 422.869 | 422.869 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,044.660 | 1,044.660 | 1,044.660 | 1 |
| relay-throughput | relay-copy | mib_per_s | 563.683 | 563.683 | 563.683 | 1 |
| relay-throughput | relay-splice | mib_per_s | 971.574 | 971.574 | 971.574 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
