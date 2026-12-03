# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.9 |  |
| udp_throughput | ok | 1.5 |  |
| relay_throughput | ok | 0.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 375.039 | 375.039 | 375.039 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 985.000 | 985.000 | 985.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 75,174.000 | 75,174.000 | 75,174.000 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 55.925 | 55.925 | 55.925 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,264.000 | 12,264.000 | 12,264.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 62.960 | 62.960 | 62.960 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 94.799 | 94.799 | 94.799 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,332.000 | 12,332.000 | 12,332.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 166.298 | 166.298 | 166.298 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 395.426 | 395.426 | 395.426 | 1 |
| udp-throughput | udp-offload | mib_per_s | 849.750 | 849.750 | 849.750 | 1 |
| relay-throughput | relay-copy | mib_per_s | 561.392 | 561.392 | 561.392 | 1 |
| relay-throughput | relay-splice | mib_per_s | 988.421 | 988.421 | 988.421 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
