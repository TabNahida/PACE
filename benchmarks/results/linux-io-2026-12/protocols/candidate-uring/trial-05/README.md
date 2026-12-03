# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 8.6 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.041 | 0.094 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.025 | 0.011 | 0.043 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.059 | 0.040 | 0.131 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.013 | 0.006 | 0.043 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.081 | 0.059 | 0.135 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.039 | 0.018 | 0.056 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.071 | 0.054 | 0.113 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.026 | 0.011 | 0.048 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.154 | 0.095 | 0.231 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.052 | 0.015 | 0.110 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.137 | 0.089 | 0.173 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.042 | 0.010 | 0.071 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.139 | 0.097 | 0.197 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.019 | 0.096 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.146 | 0.097 | 0.209 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.044 | 0.014 | 0.108 | 40 |
| websocket | 64 B | roundtrips_per_second | 67,082.014 | 67,082.014 | 67,082.014 | 1 |
| websocket | 64 B | p50_us | 14.445 | 14.445 | 14.445 | 1 |
| websocket | 64 B | p99_us | 24.167 | 24.167 | 24.167 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 25,303.973 | 25,303.973 | 25,303.973 | 1 |
| websocket | 16 KiB | p50_us | 37.379 | 37.379 | 37.379 | 1 |
| websocket | 16 KiB | p99_us | 56.568 | 56.568 | 56.568 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,516.545 | 4,516.545 | 4,516.545 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 214.272 | 214.272 | 214.272 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 276.597 | 276.597 | 276.597 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.289 | 163.038 | 163.500 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.834 | 20.669 | 21.172 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.837 | 163.458 | 164.076 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.161 | 21.054 | 21.471 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.043 | 165.558 | 217.213 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.217 | 21.720 | 72.498 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
