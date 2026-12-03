# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.8 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | epoll: warmup failed: connect: Connection refused |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.036 | 0.107 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.070 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.036 | 0.132 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.019 | 0.008 | 0.072 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.075 | 0.053 | 0.159 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.042 | 0.020 | 0.074 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.067 | 0.049 | 0.120 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.029 | 0.014 | 0.055 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.119 | 0.096 | 0.198 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.045 | 0.025 | 0.084 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.084 | 0.122 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.027 | 0.014 | 0.040 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.124 | 0.102 | 0.166 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.046 | 0.031 | 0.069 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.110 | 0.088 | 0.128 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.034 | 0.018 | 0.053 | 40 |
| websocket | 64 B | roundtrips_per_second | 74,703.707 | 74,703.707 | 74,703.707 | 1 |
| websocket | 64 B | p50_us | 12.938 | 12.938 | 12.938 | 1 |
| websocket | 64 B | p99_us | 23.256 | 23.256 | 23.256 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 30,741.383 | 30,741.383 | 30,741.383 | 1 |
| websocket | 16 KiB | p50_us | 30.729 | 30.729 | 30.729 | 1 |
| websocket | 16 KiB | p99_us | 49.951 | 49.951 | 49.951 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,224.847 | 7,224.847 | 7,224.847 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 133.806 | 133.806 | 133.806 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 184.871 | 184.871 | 184.871 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.105 | 163.723 | 164.330 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.856 | 20.764 | 21.170 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.605 | 164.433 | 164.935 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.292 | 21.155 | 21.941 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.109 | 166.061 | 218.368 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.211 | 22.053 | 73.365 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
