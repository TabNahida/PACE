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
| net-hotpaths | poll-dense | ns_per_operation | 369.656 | 369.656 | 369.656 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 977.000 | 977.000 | 977.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 75,803.600 | 75,803.600 | 75,803.600 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 57.652 | 57.652 | 57.652 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,392.000 | 13,392.000 | 13,392.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 57.288 | 57.288 | 57.288 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 89.221 | 89.221 | 89.221 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,912.000 | 12,912.000 | 12,912.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 174.765 | 174.765 | 174.765 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 421.954 | 421.954 | 421.954 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,021.780 | 1,021.780 | 1,021.780 | 1 |
| relay-throughput | relay-copy | mib_per_s | 531.608 | 531.608 | 531.608 | 1 |
| relay-throughput | relay-splice | mib_per_s | 862.226 | 862.226 | 862.226 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
