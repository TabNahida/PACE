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
| net-hotpaths | poll-dense | ns_per_operation | 133.156 | 133.156 | 133.156 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 748.000 | 748.000 | 748.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 68,886.500 | 68,886.500 | 68,886.500 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 60.707 | 60.707 | 60.707 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,216.000 | 13,216.000 | 13,216.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 53.714 | 53.714 | 53.714 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 82.194 | 82.194 | 82.194 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,036.000 | 13,036.000 | 13,036.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 266.549 | 266.549 | 266.549 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 416.327 | 416.327 | 416.327 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,414.100 | 1,414.100 | 1,414.100 | 1 |
| relay-throughput | relay-copy | mib_per_s | 761.442 | 761.442 | 761.442 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,010.590 | 1,010.590 | 1,010.590 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
