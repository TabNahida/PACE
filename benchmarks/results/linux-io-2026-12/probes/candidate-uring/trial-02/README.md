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
| net-hotpaths | poll-dense | ns_per_operation | 359.281 | 359.281 | 359.281 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 987.000 | 987.000 | 987.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 71,582.800 | 71,582.800 | 71,582.800 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 59.730 | 59.730 | 59.730 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,328.000 | 13,328.000 | 13,328.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 59.637 | 59.637 | 59.637 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 80.729 | 80.729 | 80.729 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,004.000 | 13,004.000 | 13,004.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 173.292 | 173.292 | 173.292 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 416.063 | 416.063 | 416.063 | 1 |
| udp-throughput | udp-offload | mib_per_s | 905.921 | 905.921 | 905.921 | 1 |
| relay-throughput | relay-copy | mib_per_s | 543.051 | 543.051 | 543.051 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,012.540 | 1,012.540 | 1,012.540 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
