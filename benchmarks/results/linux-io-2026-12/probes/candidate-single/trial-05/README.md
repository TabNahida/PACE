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
| net-hotpaths | poll-dense | ns_per_operation | 137.328 | 137.328 | 137.328 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 764.000 | 764.000 | 764.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 63,109.000 | 63,109.000 | 63,109.000 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 63.395 | 63.395 | 63.395 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,344.000 | 12,344.000 | 12,344.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 51.930 | 51.930 | 51.930 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 82.339 | 82.339 | 82.339 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,040.000 | 12,040.000 | 12,040.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 277.918 | 277.918 | 277.918 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 408.116 | 408.116 | 408.116 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,554.940 | 1,554.940 | 1,554.940 | 1 |
| relay-throughput | relay-copy | mib_per_s | 781.039 | 781.039 | 781.039 | 1 |
| relay-throughput | relay-splice | mib_per_s | 972.032 | 972.032 | 972.032 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
