# Baseline: None

- Host: NAS Linux x86_64 candidate OpenSSL (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 3
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 1.5 |  |
| net_hotpaths | ok | 0.9 |  |
| components | ok | 0.5 |  |
| router | ok | 0.4 |  |
| gateway_components | ok | 9.8 |  |
| http_close | ok | 6.6 |  |
| protocol_multiplex | ok | 17.7 |  |
| websocket | ok | 17.2 |  |
| quic_transport | ok | 2.2 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 786.000 | 784.000 | 809.000 | 3 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 812.000 | 805.000 | 909.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 1,044.000 | 1,018.000 | 1,049.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 1,173.000 | 1,152.000 | 1,589.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 764.000 | 759.000 | 784.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 887.000 | 872.000 | 910.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 33,397.000 | 33,396.000 | 33,704.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 51,955.000 | 39,333.000 | 53,414.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 11,545.000 | 11,344.000 | 11,578.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 13,075.000 | 12,557.000 | 21,563.000 | 3 |
| net-hotpaths | poll-dense | ns_per_operation | 135.969 | 132.703 | 136.219 | 3 |
| net-hotpaths | poll-sparse | ns_per_operation | 770.000 | 767.000 | 993.000 | 3 |
| net-hotpaths | udp | ns_per_operation | 62,893.700 | 62,090.600 | 69,254.600 | 3 |
| router | 16 routes | ns_per_operation | 279.401 | 277.632 | 279.779 | 3 |
| router | 1024 routes | ns_per_operation | 296.348 | 296.061 | 300.105 | 3 |
| gateway-components | fnv / 1 workers | operations_per_second | 179,252.000 | 177,211.000 | 179,408.000 | 3 |
| gateway-components | xxh / 1 workers | operations_per_second | 2,718,740.000 | 2,716,090.000 | 2,721,810.000 | 3 |
| gateway-components | shared / 1 workers | operations_per_second | 2,718,140.000 | 2,711,350.000 | 2,731,310.000 | 3 |
| gateway-components | local / 1 workers | operations_per_second | 3,027,810.000 | 3,020,920.000 | 3,031,480.000 | 3 |
| gateway-components | shared / 2 workers | operations_per_second | 2,502,360.000 | 2,331,780.000 | 2,638,250.000 | 3 |
| gateway-components | local / 2 workers | operations_per_second | 5,859,180.000 | 5,712,400.000 | 5,864,620.000 | 3 |
| gateway-components | shared / 4 workers | operations_per_second | 2,010,550.000 | 1,993,850.000 | 2,038,700.000 | 3 |
| gateway-components | local / 4 workers | operations_per_second | 7,861,890.000 | 6,794,060.000 | 7,920,790.000 | 3 |
| gateway-components | shared / 8 workers | operations_per_second | 1,650,870.000 | 1,630,000.000 | 1,655,840.000 | 3 |
| gateway-components | local / 8 workers | operations_per_second | 9,016,410.000 | 7,150,680.000 | 9,110,490.000 | 3 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.037 | 0.173 | 120 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.060 | 120 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.067 | 0.041 | 0.157 | 120 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.024 | 0.010 | 0.081 | 120 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.081 | 0.055 | 0.171 | 120 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.045 | 0.020 | 0.079 | 120 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.070 | 0.044 | 0.148 | 120 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.027 | 0.013 | 0.079 | 120 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.118 | 0.094 | 0.201 | 120 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.047 | 0.026 | 0.107 | 120 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.083 | 0.173 | 120 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.035 | 0.014 | 0.053 | 120 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.120 | 0.098 | 0.199 | 120 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.052 | 0.031 | 0.130 | 120 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.109 | 0.086 | 0.144 | 120 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.033 | 0.019 | 0.061 | 120 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.263 | 163.253 | 165.024 | 30 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.900 | 20.745 | 21.361 | 30 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.743 | 164.406 | 165.355 | 30 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.371 | 21.206 | 22.022 | 30 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.014 | 166.355 | 219.855 | 30 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.216 | 21.916 | 74.289 | 30 |
| websocket | 64 B | roundtrips_per_second | 81,774.914 | 79,143.312 | 84,476.790 | 3 |
| websocket | 64 B | p50_us | 11.824 | 11.442 | 12.181 | 3 |
| websocket | 64 B | p99_us | 19.967 | 19.054 | 21.190 | 3 |
| websocket | 16 KiB | roundtrips_per_second | 31,938.005 | 31,664.938 | 32,311.191 | 3 |
| websocket | 16 KiB | p50_us | 29.546 | 29.310 | 29.887 | 3 |
| websocket | 16 KiB | p99_us | 47.047 | 45.505 | 47.159 | 3 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,121.263 | 7,056.433 | 7,208.894 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 133.839 | 133.739 | 135.234 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 184.845 | 183.877 | 198.197 | 3 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 67.943 | 60.727 | 68.007 | 3 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 12,156.000 | 12,052.000 | 12,236.000 | 3 |
| quic-transport | latency 64 B request | rtt_p50_us | 47.101 | 43.459 | 48.113 | 3 |
| quic-transport | latency 64 B request | rtt_p99_us | 67.105 | 60.704 | 68.739 | 3 |
| quic-transport | latency 64 B request | peak_rss_kib | 11,904.000 | 11,876.000 | 11,964.000 | 3 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
