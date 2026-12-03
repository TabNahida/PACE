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
| net-hotpaths | poll-dense | ns_per_operation | 358.266 | 358.266 | 358.266 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 983.000 | 983.000 | 983.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 82,600.300 | 82,600.300 | 82,600.300 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 62.361 | 62.361 | 62.361 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,428.000 | 13,428.000 | 13,428.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 53.423 | 53.423 | 53.423 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 77.748 | 77.748 | 77.748 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,192.000 | 13,192.000 | 13,192.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 161.489 | 161.489 | 161.489 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 416.784 | 416.784 | 416.784 | 1 |
| udp-throughput | udp-offload | mib_per_s | 991.492 | 991.492 | 991.492 | 1 |
| relay-throughput | relay-copy | mib_per_s | 531.728 | 531.728 | 531.728 | 1 |
| relay-throughput | relay-splice | mib_per_s | 851.228 | 851.228 | 851.228 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
