# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.6 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.7 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | epoll: warmup failed: connect: Connection refused |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.052 | 0.036 | 0.107 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.072 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.063 | 0.038 | 0.132 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.043 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.054 | 0.146 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.044 | 0.020 | 0.108 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.073 | 0.055 | 0.123 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.032 | 0.015 | 0.055 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.122 | 0.097 | 0.218 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.026 | 0.088 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.107 | 0.085 | 0.174 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.028 | 0.014 | 0.071 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.119 | 0.098 | 0.167 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.030 | 0.075 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.111 | 0.088 | 0.126 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.034 | 0.018 | 0.047 | 40 |
| websocket | 64 B | roundtrips_per_second | 80,772.962 | 80,772.962 | 80,772.962 | 1 |
| websocket | 64 B | p50_us | 12.003 | 12.003 | 12.003 | 1 |
| websocket | 64 B | p99_us | 19.061 | 19.061 | 19.061 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 31,503.248 | 31,503.248 | 31,503.248 | 1 |
| websocket | 16 KiB | p50_us | 30.009 | 30.009 | 30.009 | 1 |
| websocket | 16 KiB | p99_us | 48.209 | 48.209 | 48.209 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,199.737 | 7,199.737 | 7,199.737 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 133.969 | 133.969 | 133.969 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 182.243 | 182.243 | 182.243 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.241 | 163.925 | 164.472 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.866 | 20.741 | 21.379 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.440 | 164.312 | 164.808 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.341 | 21.294 | 21.708 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.416 | 166.026 | 217.236 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.146 | 21.960 | 73.261 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
