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
| net-hotpaths | poll-dense | ns_per_operation | 375.242 | 375.242 | 375.242 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 1,011.000 | 1,011.000 | 1,011.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 63,892.200 | 63,892.200 | 63,892.200 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 63.774 | 63.774 | 63.774 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,220.000 | 12,220.000 | 12,220.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 52.356 | 52.356 | 52.356 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 89.943 | 89.943 | 89.943 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,060.000 | 12,060.000 | 12,060.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 281.216 | 281.216 | 281.216 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 416.066 | 416.066 | 416.066 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,561.730 | 1,561.730 | 1,561.730 | 1 |
| relay-throughput | relay-copy | mib_per_s | 750.230 | 750.230 | 750.230 | 1 |
| relay-throughput | relay-splice | mib_per_s | 998.843 | 998.843 | 998.843 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
