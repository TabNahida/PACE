# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.8 |  |
| udp_throughput | ok | 1.1 |  |
| relay_throughput | ok | 0.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 146.398 | 146.398 | 146.398 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 753.000 | 753.000 | 753.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 65,933.900 | 65,933.900 | 65,933.900 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 63.864 | 63.864 | 63.864 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,292.000 | 13,292.000 | 13,292.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 54.998 | 54.998 | 54.998 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 104.792 | 104.792 | 104.792 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,828.000 | 12,828.000 | 12,828.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 259.967 | 259.967 | 259.967 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 407.989 | 407.989 | 407.989 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,467.490 | 1,467.490 | 1,467.490 | 1 |
| relay-throughput | relay-copy | mib_per_s | 753.435 | 753.435 | 753.435 | 1 |
| relay-throughput | relay-splice | mib_per_s | 987.625 | 987.625 | 987.625 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
