# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 6.2 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.058 | 0.041 | 0.111 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.029 | 0.013 | 0.079 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.050 | 0.036 | 0.114 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.017 | 0.007 | 0.028 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.086 | 0.060 | 0.137 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.046 | 0.022 | 0.087 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.072 | 0.055 | 0.152 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.014 | 0.096 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.136 | 0.106 | 0.283 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.050 | 0.029 | 0.098 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.103 | 0.083 | 0.163 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.021 | 0.011 | 0.032 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.128 | 0.107 | 0.254 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.049 | 0.032 | 0.109 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.111 | 0.090 | 0.222 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.032 | 0.015 | 0.090 | 40 |
| websocket | 64 B | roundtrips_per_second | 64,796.733 | 64,796.733 | 64,796.733 | 1 |
| websocket | 64 B | p50_us | 14.960 | 14.960 | 14.960 | 1 |
| websocket | 64 B | p99_us | 26.646 | 26.646 | 26.646 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 27,101.304 | 27,101.304 | 27,101.304 | 1 |
| websocket | 16 KiB | p50_us | 34.691 | 34.691 | 34.691 | 1 |
| websocket | 16 KiB | p99_us | 63.348 | 63.348 | 63.348 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,850.540 | 6,850.540 | 6,850.540 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 140.146 | 140.146 | 140.146 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 191.413 | 191.413 | 191.413 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.295 | 162.831 | 163.635 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.746 | 20.588 | 21.286 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.779 | 163.572 | 164.207 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.181 | 21.046 | 21.478 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.370 | 166.024 | 218.449 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.003 | 21.759 | 73.882 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
