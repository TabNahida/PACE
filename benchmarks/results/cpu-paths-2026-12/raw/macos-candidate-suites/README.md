# Baseline: v1.0.0-beta.1-9-gddb6d58-dirty

- Host: macOS arm64 candidate OpenSSL (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 3
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| runtime_hotpaths | ok | 1.3 |  |
| net_hotpaths | ok | 1.2 |  |
| components | ok | 4.2 |  |
| router | ok | 0.3 |  |
| gateway_components | ok | 5.7 |  |
| http_close | ok | 7.1 |  |
| protocol_multiplex | ok | 21.1 |  |
| websocket | ok | 6.9 |  |
| quic_transport | skipped | 0.0 | pace_quic_transport is built only on Linux |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| runtime-hotpaths | cancel sparse / 0 background | p50_ns | 250.000 | 250.000 | 458.000 | 3 |
| runtime-hotpaths | cancel sparse / 0 background | p99_ns | 292.000 | 292.000 | 709.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p50_ns | 291.000 | 291.000 | 459.000 | 3 |
| runtime-hotpaths | cancel sparse / 65536 background | p99_ns | 292.000 | 292.000 | 500.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p50_ns | 2,084.000 | 1,917.000 | 2,167.000 | 3 |
| runtime-hotpaths | readiness / 1 socket | p99_ns | 19,208.000 | 15,750.000 | 20,833.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p50_ns | 26,875.000 | 26,291.000 | 102,625.000 | 3 |
| runtime-hotpaths | readiness / 256 sockets | p99_ns | 33,166.000 | 30,500.000 | 117,959.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p50_ns | 2,833.000 | 2,709.000 | 2,916.000 | 3 |
| runtime-hotpaths | inbox / 65536 roots | p99_ns | 4,167.000 | 3,542.000 | 4,209.000 | 3 |
| net-hotpaths | poll-dense | ns_per_operation | 124.672 | 122.070 | 379.555 | 3 |
| net-hotpaths | poll-sparse | ns_per_operation | 2,542.000 | 2,416.000 | 11,375.000 | 3 |
| net-hotpaths | udp | ns_per_operation | 56,258.000 | 51,078.000 | 71,462.000 | 3 |
| router | 16 routes | ns_per_operation | 61.246 | 60.446 | 123.313 | 3 |
| router | 1024 routes | ns_per_operation | 75.648 | 68.960 | 92.099 | 3 |
| gateway-components | fnv / 1 workers | operations_per_second | 295,060.000 | 285,050.000 | 295,164.000 | 3 |
| gateway-components | xxh / 1 workers | operations_per_second | 7,106,570.000 | 6,992,180.000 | 7,152,110.000 | 3 |
| gateway-components | shared / 1 workers | operations_per_second | 6,676,380.000 | 6,659,850.000 | 6,680,710.000 | 3 |
| gateway-components | local / 1 workers | operations_per_second | 6,717,970.000 | 6,651,450.000 | 6,737,400.000 | 3 |
| gateway-components | shared / 2 workers | operations_per_second | 4,146,330.000 | 3,780,560.000 | 4,253,150.000 | 3 |
| gateway-components | local / 2 workers | operations_per_second | 8,519,460.000 | 7,971,470.000 | 10,241,500.000 | 3 |
| gateway-components | shared / 4 workers | operations_per_second | 3,900,140.000 | 3,885,150.000 | 4,015,260.000 | 3 |
| gateway-components | local / 4 workers | operations_per_second | 23,428,100.000 | 23,328,700.000 | 23,440,300.000 | 3 |
| gateway-components | shared / 8 workers | operations_per_second | 2,690,680.000 | 2,684,300.000 | 2,713,090.000 | 3 |
| gateway-components | local / 8 workers | operations_per_second | 32,972,800.000 | 31,389,300.000 | 36,707,600.000 | 3 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.048 | 0.030 | 0.208 | 120 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.022 | 0.012 | 0.042 | 120 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.089 | 0.042 | 0.136 | 120 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.040 | 0.018 | 0.081 | 120 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.041 | 0.030 | 0.100 | 120 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.020 | 0.013 | 0.036 | 120 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.092 | 0.043 | 0.129 | 120 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.044 | 0.021 | 0.070 | 120 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.077 | 0.033 | 0.110 | 120 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.032 | 0.012 | 0.058 | 120 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.095 | 0.050 | 0.182 | 120 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.038 | 0.019 | 0.098 | 120 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.078 | 0.036 | 0.120 | 120 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.036 | 0.014 | 0.069 | 120 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.103 | 0.039 | 0.199 | 120 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.043 | 0.015 | 0.142 | 120 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 193.424 | 187.790 | 196.802 | 30 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 24.538 | 22.916 | 25.062 | 30 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 192.911 | 183.029 | 194.964 | 30 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 24.770 | 23.193 | 25.790 | 30 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 195.755 | 190.093 | 251.466 | 30 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 25.397 | 24.049 | 80.354 | 30 |
| websocket | 64 B | roundtrips_per_second | 104,173.916 | 100,305.304 | 104,449.596 | 3 |
| websocket | 64 B | p50_us | 9.167 | 9.166 | 9.250 | 3 |
| websocket | 64 B | p99_us | 16.083 | 15.708 | 20.125 | 3 |
| websocket | 16 KiB | roundtrips_per_second | 56,313.643 | 56,169.980 | 56,513.601 | 3 |
| websocket | 16 KiB | p50_us | 17.000 | 16.959 | 17.000 | 3 |
| websocket | 16 KiB | p99_us | 22.166 | 21.541 | 22.417 | 3 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 22,997.073 | 21,984.474 | 23,771.467 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 41.166 | 40.958 | 41.208 | 3 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 103.458 | 52.125 | 109.750 | 3 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
