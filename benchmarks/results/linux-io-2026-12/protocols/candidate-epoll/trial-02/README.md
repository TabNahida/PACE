# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 6.0 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.036 | 0.097 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.061 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.036 | 0.109 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.045 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.054 | 0.129 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.043 | 0.019 | 0.064 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.078 | 0.059 | 0.135 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.034 | 0.016 | 0.059 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.120 | 0.095 | 0.183 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.044 | 0.026 | 0.100 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.111 | 0.088 | 0.171 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.035 | 0.015 | 0.053 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.125 | 0.103 | 0.152 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.053 | 0.032 | 0.068 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.117 | 0.094 | 0.183 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.038 | 0.020 | 0.068 | 40 |
| websocket | 64 B | roundtrips_per_second | 78,413.252 | 78,413.252 | 78,413.252 | 1 |
| websocket | 64 B | p50_us | 12.344 | 12.344 | 12.344 | 1 |
| websocket | 64 B | p99_us | 20.077 | 20.077 | 20.077 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 29,089.825 | 29,089.825 | 29,089.825 | 1 |
| websocket | 16 KiB | p50_us | 32.448 | 32.448 | 32.448 | 1 |
| websocket | 16 KiB | p99_us | 51.373 | 51.373 | 51.373 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,891.317 | 6,891.317 | 6,891.317 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 139.562 | 139.562 | 139.562 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 194.571 | 194.571 | 194.571 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.973 | 163.592 | 164.205 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.922 | 20.743 | 21.350 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.552 | 164.324 | 165.321 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.391 | 21.189 | 21.937 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.620 | 166.256 | 216.942 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.370 | 21.484 | 73.313 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
