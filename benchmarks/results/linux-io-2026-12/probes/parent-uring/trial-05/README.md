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
| net-hotpaths | poll-dense | ns_per_operation | 374.430 | 374.430 | 374.430 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 964.000 | 964.000 | 964.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 60,771.200 | 60,771.200 | 60,771.200 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.281 | 61.281 | 61.281 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,428.000 | 12,428.000 | 12,428.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 50.547 | 50.547 | 50.547 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 73.969 | 73.969 | 73.969 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,060.000 | 12,060.000 | 12,060.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 280.007 | 280.007 | 280.007 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 422.373 | 422.373 | 422.373 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,547.460 | 1,547.460 | 1,547.460 | 1 |
| relay-throughput | relay-copy | mib_per_s | 751.942 | 751.942 | 751.942 | 1 |
| relay-throughput | relay-splice | mib_per_s | 996.060 | 996.060 | 996.060 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
