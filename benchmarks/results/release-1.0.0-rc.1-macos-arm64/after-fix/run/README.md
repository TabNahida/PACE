# Baseline: v1.0.0-rc.1-9-gce8c4c62

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| gateway_components | ok | 9.5 |  |
| http_close | ok | 11.7 |  |
| protocol_multiplex | ok | 34.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| gateway-components | fnv / 1 workers | operations_per_second | 295,044.000 | 275,801.000 | 295,091.000 | 5 |
| gateway-components | xxh / 1 workers | operations_per_second | 7,289,830.000 | 7,278,450.000 | 7,304,940.000 | 5 |
| gateway-components | shared / 1 workers | operations_per_second | 6,977,170.000 | 6,873,290.000 | 7,166,590.000 | 5 |
| gateway-components | local / 1 workers | operations_per_second | 6,868,270.000 | 6,734,910.000 | 6,898,390.000 | 5 |
| gateway-components | shared / 2 workers | operations_per_second | 3,385,170.000 | 3,374,470.000 | 3,868,590.000 | 5 |
| gateway-components | local / 2 workers | operations_per_second | 9,253,780.000 | 7,504,730.000 | 10,048,500.000 | 5 |
| gateway-components | shared / 4 workers | operations_per_second | 3,764,340.000 | 3,742,520.000 | 3,918,320.000 | 5 |
| gateway-components | local / 4 workers | operations_per_second | 23,223,600.000 | 23,005,000.000 | 23,295,500.000 | 5 |
| gateway-components | shared / 8 workers | operations_per_second | 2,717,030.000 | 2,677,690.000 | 2,783,350.000 | 5 |
| gateway-components | local / 8 workers | operations_per_second | 31,445,400.000 | 28,814,900.000 | 35,452,900.000 | 5 |
| http-close | tcp / length / peer close +0 ms | request_ms | 0.046 | 0.029 | 0.116 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.021 | 0.011 | 0.046 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.085 | 0.039 | 0.136 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.036 | 0.015 | 0.081 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.040 | 0.028 | 0.084 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.019 | 0.012 | 0.036 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.087 | 0.033 | 0.149 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.015 | 0.066 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.075 | 0.032 | 0.107 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.032 | 0.012 | 0.054 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.096 | 0.040 | 0.160 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.038 | 0.017 | 0.092 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.075 | 0.035 | 0.107 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.034 | 0.016 | 0.061 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.101 | 0.045 | 0.233 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.042 | 0.017 | 0.173 | 200 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 192.998 | 188.216 | 196.326 | 50 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 24.879 | 22.575 | 25.311 | 50 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 193.160 | 187.495 | 196.439 | 50 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 25.593 | 23.594 | 25.847 | 50 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 196.025 | 192.233 | 252.886 | 50 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 25.459 | 23.339 | 79.736 | 50 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
