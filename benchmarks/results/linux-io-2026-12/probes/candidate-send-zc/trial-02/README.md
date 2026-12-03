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
| relay_throughput | ok | 0.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 369.281 | 369.281 | 369.281 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 1,009.000 | 1,009.000 | 1,009.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 82,332.500 | 82,332.500 | 82,332.500 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 56.680 | 56.680 | 56.680 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,292.000 | 13,292.000 | 13,292.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 51.718 | 51.718 | 51.718 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 88.744 | 88.744 | 88.744 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,056.000 | 13,056.000 | 13,056.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 170.630 | 170.630 | 170.630 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 412.804 | 412.804 | 412.804 | 1 |
| udp-throughput | udp-offload | mib_per_s | 872.267 | 872.267 | 872.267 | 1 |
| relay-throughput | relay-copy | mib_per_s | 513.007 | 513.007 | 513.007 | 1 |
| relay-throughput | relay-splice | mib_per_s | 865.089 | 865.089 | 865.089 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
