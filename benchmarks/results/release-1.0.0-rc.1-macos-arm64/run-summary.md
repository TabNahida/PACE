# Baseline: v1.0.0-rc.1-3-g5380f402

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 2.1 |  |
| net_hotpaths | ok | 1.6 |  |
| components | ok | 6.7 |  |
| router | ok | 0.3 |  |
| inbox_allocations | ok | 0.2 |  |
| tcp_echo | ok | 3.2 |  |
| scaling | ok | 4.8 |  |
| websocket | ok | 11.2 |  |
| http_close | ok | 11.6 |  |
| protocol_multiplex | ok | 35.0 |  |
| gateway_components | ok | 9.4 |  |
| quic_transport | ok | 2.3 |  |
| http_gateway | skipped | 0.0 | the nginx gateway comparison uses pace_http_load, which is built only on Linux |
| udp_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |
| relay_throughput | skipped | 0.0 | pace_socket_throughput was not built in $SOURCE/build/baseline |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 250.000 | 250.000 | 1,291.000 | 5 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 292.000 | 250.000 | 1,416.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 291.000 | 250.000 | 666.000 | 5 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 292.000 | 292.000 | 750.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 2,042.000 | 1,792.000 | 13,291.000 | 5 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 20,750.000 | 14,167.000 | 23,042.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 25,375.000 | 25,042.000 | 90,208.000 | 5 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 31,583.000 | 29,125.000 | 95,501.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 2,833.000 | 2,667.000 | 2,958.000 | 5 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 4,584.000 | 4,292.000 | 6,541.000 | 5 |
| net-hotpaths | poll-dense | ns_per_operation | 119.461 | 114.914 | 345.703 | 5 |
| net-hotpaths | poll-sparse | ns_per_operation | 2,334.000 | 1,792.000 | 13,583.000 | 5 |
| net-hotpaths | udp | ns_per_operation | 47,288.300 | 46,790.700 | 53,728.100 | 5 |
| router | 16 routes | ns_per_operation | 65.292 | 64.847 | 125.625 | 5 |
| router | 1024 routes | ns_per_operation | 74.193 | 72.681 | 98.282 | 5 |
| inbox-allocations | 10000 rounds | reactor_allocations | 2.000 | 2.000 | 2.000 | 1 |
| websocket | 64 B | roundtrips_per_second | 105,081.662 | 103,458.934 | 105,462.071 | 5 |
| websocket | 64 B | p50_us | 9.042 | 9.042 | 9.083 | 5 |
| websocket | 64 B | p99_us | 16.125 | 15.708 | 17.000 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 57,508.474 | 57,167.748 | 57,784.722 | 5 |
| websocket | 16 KiB | p50_us | 16.375 | 16.333 | 16.459 | 5 |
| websocket | 16 KiB | p99_us | 22.167 | 21.958 | 23.292 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 22,923.289 | 22,223.379 | 23,120.131 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 42.125 | 41.958 | 42.333 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 56.542 | 52.583 | 100.625 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.064 | 0.027 | 0.105 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.008 | 0.048 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.086 | 0.034 | 0.139 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.038 | 0.015 | 0.082 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.040 | 0.029 | 0.085 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.020 | 0.012 | 0.035 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.090 | 0.041 | 0.210 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.043 | 0.018 | 0.075 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.077 | 0.032 | 0.157 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.033 | 0.014 | 0.100 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.096 | 0.048 | 0.136 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.039 | 0.017 | 0.075 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.075 | 0.036 | 0.157 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.033 | 0.016 | 0.119 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.100 | 0.033 | 0.347 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.013 | 0.224 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 192.821 | 189.302 | 196.344 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 24.860 | 21.713 | 25.311 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 193.191 | 189.740 | 195.837 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 25.707 | 23.291 | 25.896 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 195.460 | 191.033 | 252.533 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 25.580 | 22.808 | 79.725 | 50 |
| gateway-components | fnv / 1 workers | operations_per_second | 294,039.000 | 281,264.000 | 294,838.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 7,286,890.000 | 7,272,790.000 | 7,294,090.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 6,974,560.000 | 6,733,380.000 | 7,104,400.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 6,749,550.000 | 6,708,080.000 | 6,858,360.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 3,833,930.000 | 3,820,830.000 | 4,575,690.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 9,698,110.000 | 6,375,380.000 | 10,090,300.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 3,726,360.000 | 3,685,230.000 | 3,834,550.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 23,016,500.000 | 22,320,200.000 | 23,201,100.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 2,683,920.000 | 2,659,280.000 | 2,708,180.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 32,268,300.000 | 28,225,000.000 | 33,384,700.000 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | goodput_mib_s | 235.611 | 201.214 | 238.504 | 5 |
| quic-transport | bulk 32 MiB / 16 KiB writes | peak_rss_kib | 16,944.000 | 16,880.000 | 17,632.000 | 5 |
| quic-transport | latency 64 B request | rtt_p50_us | 61.333 | 61.333 | 61.334 | 5 |
| quic-transport | latency 64 B request | rtt_p99_us | 74.667 | 74.333 | 77.416 | 5 |
| quic-transport | latency 64 B request | peak_rss_kib | 16,608.000 | 16,432.000 | 16,640.000 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
