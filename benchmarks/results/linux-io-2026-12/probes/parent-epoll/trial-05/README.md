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
| net-hotpaths | poll-dense | ns_per_operation | 141.359 | 141.359 | 141.359 | 1 |
| net-hotpaths | poll-sparse | ns_per_operation | 762.000 | 762.000 | 762.000 | 1 |
| net-hotpaths | udp | ns_per_operation | 64,562.700 | 64,562.700 | 64,562.700 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 64.443 | 64.443 | 64.443 | 1 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,392.000 | 12,392.000 | 12,392.000 | 1 |
| quic-transport | latency 64 B request | rtt_p50_us | 48.201 | 48.201 | 48.201 | 1 |
| quic-transport | latency 64 B request | rtt_p99_us | 82.593 | 82.593 | 82.593 | 1 |
| quic-transport | latency 64 B request | peak_rss_kib | 12,064.000 | 12,064.000 | 12,064.000 | 1 |
| udp-throughput | udp-single | mib_per_s | 278.717 | 278.717 | 278.717 | 1 |
| udp-throughput | udp-mmsg | mib_per_s | 417.176 | 417.176 | 417.176 | 1 |
| udp-throughput | udp-offload | mib_per_s | 1,407.690 | 1,407.690 | 1,407.690 | 1 |
| relay-throughput | relay-copy | mib_per_s | 747.882 | 747.882 | 747.882 | 1 |
| relay-throughput | relay-splice | mib_per_s | 1,008.880 | 1,008.880 | 1,008.880 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
