# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.6 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 8.2 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.057 | 0.041 | 0.185 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.011 | 0.043 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.040 | 0.106 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.017 | 0.006 | 0.061 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.088 | 0.064 | 0.129 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.018 | 0.062 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.071 | 0.055 | 0.133 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.024 | 0.012 | 0.089 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.149 | 0.095 | 0.246 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.053 | 0.015 | 0.125 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.128 | 0.088 | 0.209 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.033 | 0.009 | 0.085 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.158 | 0.102 | 0.290 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.052 | 0.019 | 0.104 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.138 | 0.093 | 0.227 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.047 | 0.014 | 0.112 | 40 |
| websocket | 64 B | roundtrips_per_second | 68,074.386 | 68,074.386 | 68,074.386 | 1 |
| websocket | 64 B | p50_us | 14.207 | 14.207 | 14.207 | 1 |
| websocket | 64 B | p99_us | 23.656 | 23.656 | 23.656 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 28,168.613 | 28,168.613 | 28,168.613 | 1 |
| websocket | 16 KiB | p50_us | 33.679 | 33.679 | 33.679 | 1 |
| websocket | 16 KiB | p99_us | 51.324 | 51.324 | 51.324 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,713.600 | 4,713.600 | 4,713.600 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 204.946 | 204.946 | 204.946 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 278.170 | 278.170 | 278.170 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.263 | 162.991 | 163.782 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.712 | 20.602 | 21.153 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.568 | 163.261 | 164.153 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.141 | 20.965 | 21.352 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.117 | 165.816 | 217.306 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.104 | 21.856 | 72.740 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
