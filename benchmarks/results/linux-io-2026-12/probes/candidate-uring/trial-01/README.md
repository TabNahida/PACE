# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 1.0 |  |
| udp_throughput | ok | 1.4 |  |
| relay_throughput | ok | 0.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 361.594 | 361.594 | 361.594 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 986.000 | 986.000 | 986.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 74,666.200 | 74,666.200 | 74,666.200 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 48.750 | 48.750 | 48.750 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,456.000 | 13,456.000 | 13,456.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 62.451 | 62.451 | 62.451 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 95.568 | 95.568 | 95.568 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,308.000 | 13,308.000 | 13,308.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 176.762 | 176.762 | 176.762 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 415.053 | 415.053 | 415.053 | 1 |
| udp-throughput | udp-offload | mib_per_s | 970.365 | 970.365 | 970.365 | 1 |
| relay-throughput | relay-copy | mib_per_s | 559.149 | 559.149 | 559.149 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,010.040 | 1,010.040 | 1,010.040 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
