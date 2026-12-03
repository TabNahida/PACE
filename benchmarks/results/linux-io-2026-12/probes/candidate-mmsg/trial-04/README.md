# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.9 |  |
| udp_throughput | ok | 1.0 |  |
| relay_throughput | ok | 0.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 137.570 | 137.570 | 137.570 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 762.000 | 762.000 | 762.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 64,463.300 | 64,463.300 | 64,463.300 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 57.165 | 57.165 | 57.165 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,244.000 | 13,244.000 | 13,244.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 53.974 | 53.974 | 53.974 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 80.329 | 80.329 | 80.329 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,872.000 | 12,872.000 | 12,872.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 278.455 | 278.455 | 278.455 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 418.719 | 418.719 | 418.719 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,406.910 | 1,406.910 | 1,406.910 | 1 |
| relay-throughput | relay-copy | mib_per_s | 758.223 | 758.223 | 758.223 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,015.630 | 1,015.630 | 1,015.630 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
