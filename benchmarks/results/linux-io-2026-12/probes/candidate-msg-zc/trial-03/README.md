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
| net-hotpaths | poll-dense | ns_per_operation | 364.281 | 364.281 | 364.281 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 1,041.000 | 1,041.000 | 1,041.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 78,905.400 | 78,905.400 | 78,905.400 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.654 | 61.654 | 61.654 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,300.000 | 13,300.000 | 13,300.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 58.620 | 58.620 | 58.620 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 94.928 | 94.928 | 94.928 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,964.000 | 12,964.000 | 12,964.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 165.867 | 165.867 | 165.867 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 410.582 | 410.582 | 410.582 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,003.780 | 1,003.780 | 1,003.780 | 1 |
| relay-throughput | relay-copy | mib_per_s | 511.946 | 511.946 | 511.946 | 1 |
| relay-throughput | relay-splice | mib_per_s | 865.675 | 865.675 | 865.675 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
