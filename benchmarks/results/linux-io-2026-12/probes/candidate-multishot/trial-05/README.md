# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| net_hotpaths | ok | 0.3 |  |
| quic_transport | ok | 1.0 |  |
| udp_throughput | ok | 1.4 |  |
| relay_throughput | ok | 0.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| net-hotpaths | poll-dense | ns_per_operation | 371.484 | 371.484 | 371.484 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 978.000 | 978.000 | 978.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 77,841.600 | 77,841.600 | 77,841.600 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 44.822 | 44.822 | 44.822 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,284.000 | 12,284.000 | 12,284.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 62.442 | 62.442 | 62.442 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 94.835 | 94.835 | 94.835 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,964.000 | 11,964.000 | 11,964.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 170.893 | 170.893 | 170.893 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 421.778 | 421.778 | 421.778 | 1 |
| udp-throughput | udp-offload | mib_per_s | 962.024 | 962.024 | 962.024 | 1 |
| relay-throughput | relay-copy | mib_per_s | 544.981 | 544.981 | 544.981 | 1 |
| relay-throughput | relay-splice | mib_per_s | 998.323 | 998.323 | 998.323 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
