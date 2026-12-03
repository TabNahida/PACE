# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 0.8 |  |
| udp_throughput | ok | 1.5 |  |
| relay_throughput | ok | 0.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 362.977 | 362.977 | 362.977 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 999.000 | 999.000 | 999.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 80,012.800 | 80,012.800 | 80,012.800 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.008 | 61.008 | 61.008 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,432.000 | 13,432.000 | 13,432.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 58.403 | 58.403 | 58.403 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 77.648 | 77.648 | 77.648 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 13,108.000 | 13,108.000 | 13,108.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 159.766 | 159.766 | 159.766 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 415.396 | 415.396 | 415.396 | 1 |
| udp-throughput | udp-offload | mib_per_s | 863.724 | 863.724 | 863.724 | 1 |
| relay-throughput | relay-copy | mib_per_s | 532.345 | 532.345 | 532.345 | 1 |
| relay-throughput | relay-splice | mib_per_s | 870.704 | 870.704 | 870.704 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
