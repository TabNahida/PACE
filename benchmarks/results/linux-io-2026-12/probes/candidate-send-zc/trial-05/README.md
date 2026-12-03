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
| net-hotpaths | poll-dense | ns_per_operation | 371.430 | 371.430 | 371.430 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 995.000 | 995.000 | 995.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 73,721.900 | 73,721.900 | 73,721.900 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 61.162 | 61.162 | 61.162 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 13,580.000 | 13,580.000 | 13,580.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 62.063 | 62.063 | 62.063 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 88.543 | 88.543 | 88.543 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,868.000 | 12,868.000 | 12,868.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 171.388 | 171.388 | 171.388 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 417.565 | 417.565 | 417.565 | 1 |
| udp-throughput | udp-offload | mib_per_s | 951.486 | 951.486 | 951.486 | 1 |
| relay-throughput | relay-copy | mib_per_s | 521.939 | 521.939 | 521.939 | 1 |
| relay-throughput | relay-splice | mib_per_s | 864.660 | 864.660 | 864.660 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
