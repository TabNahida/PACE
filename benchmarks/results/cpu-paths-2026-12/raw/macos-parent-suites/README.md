# Baseline: v1.0.0-beta.1-9-gddb6d58-dirty

- Host: macOS arm64 parent ddb6d58 OpenSSL (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 3
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 1.4 |  |
| net_hotpaths | ok | 1.1 |  |
| components | ok | 4.2 |  |
| router | ok | 0.3 |  |
| gateway_components | ok | 5.6 |  |
| http_close | ok | 6.9 |  |
| protocol_multiplex | ok | 21.2 |  |
| websocket | ok | 7.0 |  |
| quic_transport | skipped | 0.0 | pace_quic_transport is built only on Linux |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 250.000 | 250.000 | 1,208.000 | 3 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 292.000 | 292.000 | 1,459.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 292.000 | 292.000 | 625.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 333.000 | 292.000 | 750.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 2,042.000 | 1,833.000 | 3,291.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 21,083.000 | 14,875.000 | 21,667.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 26,250.000 | 26,167.000 | 85,416.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 34,625.000 | 32,542.000 | 90,417.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 3,875.000 | 3,750.000 | 3,917.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 4,583.000 | 4,167.000 | 5,000.000 | 3 |
| net-hotpaths | poll-dense | ns_per_operation | 120.438 | 118.820 | 348.633 | 3 |
| net-hotpaths | poll-sparse | ns_per_operation | 2,083.000 | 1,917.000 | 2,416.000 | 3 |
| net-hotpaths | udp | ns_per_operation | 52,170.700 | 51,671.300 | 52,339.400 | 3 |
| router | 16 routes | ns_per_operation | 72.203 | 71.442 | 150.908 | 3 |
| router | 1024 routes | ns_per_operation | 82.586 | 77.732 | 104.412 | 3 |
| gateway-components | fnv / 1 workers | operations_per_second | 293,916.000 | 285,935.000 | 295,248.000 | 3 |
| gateway-components | xxh / 1 workers | operations_per_second | 7,271,950.000 | 7,106,760.000 | 7,275,510.000 | 3 |
| gateway-components | shared / 1 workers | operations_per_second | 6,784,760.000 | 6,776,810.000 | 6,901,850.000 | 3 |
| gateway-components | local / 1 workers | operations_per_second | 6,817,390.000 | 6,765,320.000 | 6,841,070.000 | 3 |
| gateway-components | shared / 2 workers | operations_per_second | 4,017,080.000 | 3,920,890.000 | 4,037,230.000 | 3 |
| gateway-components | local / 2 workers | operations_per_second | 8,982,060.000 | 8,459,330.000 | 9,465,120.000 | 3 |
| gateway-components | shared / 4 workers | operations_per_second | 3,950,700.000 | 3,931,110.000 | 4,008,370.000 | 3 |
| gateway-components | local / 4 workers | operations_per_second | 23,345,300.000 | 22,815,900.000 | 23,628,200.000 | 3 |
| gateway-components | shared / 8 workers | operations_per_second | 2,693,320.000 | 2,678,930.000 | 2,711,430.000 | 3 |
| gateway-components | local / 8 workers | operations_per_second | 34,495,200.000 | 30,289,600.000 | 35,255,600.000 | 3 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.042 | 0.024 | 0.096 | 120 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.020 | 0.010 | 0.047 | 120 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.083 | 0.032 | 0.135 | 120 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.034 | 0.012 | 0.058 | 120 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.039 | 0.027 | 0.089 | 120 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.019 | 0.010 | 0.034 | 120 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.089 | 0.034 | 0.132 | 120 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.013 | 0.078 | 120 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.075 | 0.035 | 0.146 | 120 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.030 | 0.014 | 0.077 | 120 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.087 | 0.037 | 0.167 | 120 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.037 | 0.013 | 0.103 | 120 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.080 | 0.035 | 0.113 | 120 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.034 | 0.016 | 0.059 | 120 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.096 | 0.037 | 0.193 | 120 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.040 | 0.014 | 0.091 | 120 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 193.439 | 186.473 | 196.256 | 30 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 24.829 | 23.048 | 25.376 | 30 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 192.785 | 189.200 | 195.257 | 30 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 25.222 | 23.564 | 25.802 | 30 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 195.157 | 187.407 | 252.598 | 30 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 25.429 | 23.938 | 80.357 | 30 |
| websocket | 64 B | roundtrips_per_second | 101,241.744 | 96,698.745 | 102,824.562 | 3 |
| websocket | 64 B | p50_us | 8.875 | 8.833 | 9.125 | 3 |
| websocket | 64 B | p99_us | 17.833 | 17.000 | 23.583 | 3 |
| websocket | 16 KiB | roundtrips_per_second | 56,282.393 | 56,191.372 | 56,634.023 | 3 |
| websocket | 16 KiB | p50_us | 16.875 | 16.875 | 16.959 | 3 |
| websocket | 16 KiB | p99_us | 22.417 | 22.042 | 24.042 | 3 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 22,585.930 | 22,235.872 | 22,628.549 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 43.209 | 43.083 | 43.250 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 53.958 | 53.708 | 99.250 | 3 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
