# Baseline: v0.6.1

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.4 |  |
| udp_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |
| relay_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 137.977 | 137.977 | 137.977 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 763.000 | 763.000 | 763.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 61,629.300 | 61,629.300 | 61,629.300 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 125.928 | 125.928 | 125.928 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 11,952.000 | 11,952.000 | 11,952.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 56.294 | 56.294 | 56.294 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 102.459 | 102.459 | 102.459 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,572.000 | 11,572.000 | 11,572.000 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
