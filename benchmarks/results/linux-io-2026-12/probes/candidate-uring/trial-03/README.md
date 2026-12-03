# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.8 |  |
| udp_throughput | ok | 1.4 |  |
| relay_throughput | ok | 0.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 374.289 | 374.289 | 374.289 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 959.000 | 959.000 | 959.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 77,869.700 | 77,869.700 | 77,869.700 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.666 | 61.666 | 61.666 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,368.000 | 13,368.000 | 13,368.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 63.032 | 63.032 | 63.032 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 95.071 | 95.071 | 95.071 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,916.000 | 12,916.000 | 12,916.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 171.913 | 171.913 | 171.913 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 422.238 | 422.238 | 422.238 | 1 |
| udp-throughput | udp-offload | mib_per_s | 975.000 | 975.000 | 975.000 | 1 |
| relay-throughput | relay-copy | mib_per_s | 547.652 | 547.652 | 547.652 | 1 |
| relay-throughput | relay-splice | mib_per_s | 994.566 | 994.566 | 994.566 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
