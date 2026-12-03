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
| net-hotpaths | poll-dense | ns_per_operation | 363.633 | 363.633 | 363.633 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 994.000 | 994.000 | 994.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 74,837.300 | 74,837.300 | 74,837.300 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 57.894 | 57.894 | 57.894 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,392.000 | 13,392.000 | 13,392.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 55.365 | 55.365 | 55.365 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 104.772 | 104.772 | 104.772 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,852.000 | 12,852.000 | 12,852.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 173.709 | 173.709 | 173.709 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 412.295 | 412.295 | 412.295 | 1 |
| udp-throughput | udp-offload | mib_per_s | 964.994 | 964.994 | 964.994 | 1 |
| relay-throughput | relay-copy | mib_per_s | 562.128 | 562.128 | 562.128 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,045.500 | 1,045.500 | 1,045.500 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
