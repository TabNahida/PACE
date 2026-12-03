# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.4 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.7 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.050 | 0.035 | 0.106 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.011 | 0.036 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.055 | 0.037 | 0.118 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.054 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.071 | 0.051 | 0.138 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.039 | 0.018 | 0.062 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.067 | 0.051 | 0.166 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.015 | 0.052 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.122 | 0.097 | 0.203 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.026 | 0.089 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.108 | 0.085 | 0.145 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.036 | 0.014 | 0.038 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.117 | 0.096 | 0.179 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.045 | 0.030 | 0.064 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.112 | 0.089 | 0.177 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.019 | 0.106 | 40 |
| websocket | 64 B | roundtrips_per_second | 73,758.434 | 73,758.434 | 73,758.434 | 1 |
| websocket | 64 B | p50_us | 13.151 | 13.151 | 13.151 | 1 |
| websocket | 64 B | p99_us | 20.781 | 20.781 | 20.781 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 31,629.375 | 31,629.375 | 31,629.375 | 1 |
| websocket | 16 KiB | p50_us | 29.948 | 29.948 | 29.948 | 1 |
| websocket | 16 KiB | p99_us | 47.518 | 47.518 | 47.518 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,365.943 | 7,365.943 | 7,365.943 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 130.852 | 130.852 | 130.852 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 179.627 | 179.627 | 179.627 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.294 | 164.156 | 165.032 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.866 | 20.701 | 21.287 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.665 | 164.322 | 165.301 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.287 | 21.165 | 21.532 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.753 | 166.372 | 217.884 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.088 | 22.000 | 74.030 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
