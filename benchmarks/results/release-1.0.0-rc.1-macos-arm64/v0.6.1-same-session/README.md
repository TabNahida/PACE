# Baseline: v0.6.1-dirty

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 2.0 |  |
| net_hotpaths | ok | 1.6 |  |
| components | ok | 6.5 |  |
| router | ok | 0.3 |  |
| inbox_allocations | ok | 0.2 |  |
| tcp_echo | ok | 3.2 |  |
| scaling | ok | 4.8 |  |
| websocket | ok | 11.3 |  |
| http_close | ok | 13.0 |  |
| protocol_multiplex | ok | 34.7 |  |
| gateway_components | ok | 9.3 |  |
| quic_transport | ok | 1.4 |  |
| http_gateway | skipped | 0.0 | the nginx gateway comparison uses pace_http_load, which is built only on Linux |
| udp_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |
| relay_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 250.000 | 250.000 | 542.000 | 5 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 292.000 | 291.000 | 667.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 250.000 | 250.000 | 459.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 292.000 | 292.000 | 500.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 2,000.000 | 1,792.000 | 13,583.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 18,792.000 | 14,167.000 | 21,875.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 25,667.000 | 25,416.000 | 88,166.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 39,459.000 | 36,417.000 | 94,166.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 4,000.000 | 3,916.000 | 4,042.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 5,708.000 | 5,625.000 | 11,875.000 | 5 |
| net-hotpaths | poll-dense | ns_per_operation | 117.508 | 115.234 | 351.562 | 5 |
| net-hotpaths | poll-sparse | ns_per_operation | 2,292.000 | 1,917.000 | 2,417.000 | 5 |
| net-hotpaths | udp | ns_per_operation | 47,885.300 | 47,348.400 | 55,715.800 | 5 |
| router | 16 routes | ns_per_operation | 67.764 | 65.713 | 120.103 | 5 |
| router | 1024 routes | ns_per_operation | 80.305 | 79.351 | 101.254 | 5 |
| inbox-allocations | 10000 rounds | reactor_allocations | 2.000 | 2.000 | 2.000 | 1 |
| websocket | 64 B | roundtrips_per_second | 104,714.997 | 99,303.496 | 105,355.313 | 5 |
| websocket | 64 B | p50_us | 9.084 | 9.083 | 9.125 | 5 |
| websocket | 64 B | p99_us | 16.042 | 15.875 | 21.375 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 56,842.642 | 56,703.303 | 56,975.949 | 5 |
| websocket | 16 KiB | p50_us | 16.875 | 16.834 | 16.875 | 5 |
| websocket | 16 KiB | p99_us | 22.250 | 21.875 | 23.041 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 22,575.779 | 22,034.795 | 22,770.565 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 43.042 | 42.917 | 43.125 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 57.625 | 53.458 | 101.708 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.042 | 0.028 | 0.113 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.021 | 0.011 | 0.044 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.082 | 0.039 | 0.142 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.037 | 0.017 | 0.071 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.038 | 0.024 | 0.081 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.019 | 0.009 | 0.062 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.087 | 0.042 | 0.140 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.040 | 0.017 | 0.087 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.124 | 0.091 | 0.293 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.036 | 0.021 | 0.087 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.206 | 0.089 | 0.460 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.048 | 0.018 | 0.116 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.125 | 0.091 | 0.286 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.037 | 0.021 | 0.084 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.319 | 0.094 | 0.517 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.072 | 0.020 | 0.133 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 192.660 | 186.369 | 196.151 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 24.910 | 22.746 | 25.441 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 193.867 | 190.039 | 196.829 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 25.242 | 22.913 | 25.612 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 190.127 | 185.125 | 196.917 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 26.344 | 24.584 | 27.333 | 50 |
| gateway-components | fnv / 1 workers | operations_per_second | 294,895.000 | 278,731.000 | 294,983.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 7,281,630.000 | 7,263,320.000 | 7,293,000.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 7,137,830.000 | 7,005,530.000 | 7,167,410.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 7,034,950.000 | 6,920,650.000 | 7,271,330.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 3,955,350.000 | 3,424,820.000 | 3,999,390.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 6,469,660.000 | 6,323,360.000 | 10,028,800.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 3,836,980.000 | 3,637,260.000 | 3,896,650.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 23,533,800.000 | 21,792,800.000 | 23,756,100.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 2,719,370.000 | 2,713,350.000 | 2,753,470.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 31,289,200.000 | 30,166,300.000 | 34,126,500.000 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 220.604 | 190.002 | 221.792 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 8,528.000 | 8,464.000 | 8,560.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 53.500 | 52.416 | 54.791 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 79.625 | 76.000 | 79.875 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 7,728.000 | 7,632.000 | 7,776.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
