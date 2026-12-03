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
| net-hotpaths | poll-dense | ns_per_operation | 140.453 | 140.453 | 140.453 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 759.000 | 759.000 | 759.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 65,546.300 | 65,546.300 | 65,546.300 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 59.710 | 59.710 | 59.710 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,248.000 | 12,248.000 | 12,248.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 47.920 | 47.920 | 47.920 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 80.346 | 80.346 | 80.346 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,028.000 | 12,028.000 | 12,028.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 276.118 | 276.118 | 276.118 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 421.480 | 421.480 | 421.480 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,504.960 | 1,504.960 | 1,504.960 | 1 |
| relay-throughput | relay-copy | mib_per_s | 767.618 | 767.618 | 767.618 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,018.090 | 1,018.090 | 1,018.090 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
