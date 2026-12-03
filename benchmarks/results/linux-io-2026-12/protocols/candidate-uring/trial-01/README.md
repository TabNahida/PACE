# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 9.0 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.055 | 0.040 | 0.171 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.011 | 0.046 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.057 | 0.041 | 0.167 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.013 | 0.006 | 0.024 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.085 | 0.060 | 0.168 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.018 | 0.063 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.071 | 0.055 | 0.143 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.026 | 0.011 | 0.080 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.155 | 0.099 | 0.256 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.054 | 0.015 | 0.147 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.129 | 0.090 | 0.180 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.035 | 0.010 | 0.091 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.156 | 0.100 | 0.229 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.060 | 0.020 | 0.134 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.141 | 0.092 | 0.276 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.044 | 0.014 | 0.115 | 40 |
| websocket | 64 B | roundtrips_per_second | 67,144.330 | 67,144.330 | 67,144.330 | 1 |
| websocket | 64 B | p50_us | 14.348 | 14.348 | 14.348 | 1 |
| websocket | 64 B | p99_us | 29.385 | 29.385 | 29.385 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 26,427.625 | 26,427.625 | 26,427.625 | 1 |
| websocket | 16 KiB | p50_us | 35.926 | 35.926 | 35.926 | 1 |
| websocket | 16 KiB | p99_us | 53.264 | 53.264 | 53.264 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,247.323 | 4,247.323 | 4,247.323 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 226.842 | 226.842 | 226.842 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 303.367 | 303.367 | 303.367 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.315 | 163.181 | 163.554 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.773 | 20.637 | 21.267 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.958 | 163.496 | 164.161 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.139 | 20.965 | 21.542 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.420 | 165.786 | 218.843 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.173 | 21.950 | 73.098 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
