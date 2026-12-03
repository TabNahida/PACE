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
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.050 | 0.036 | 0.118 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.012 | 0.039 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.056 | 0.039 | 0.136 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.019 | 0.008 | 0.072 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.071 | 0.050 | 0.141 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.039 | 0.019 | 0.080 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.069 | 0.052 | 0.127 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.015 | 0.057 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.125 | 0.097 | 0.218 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.049 | 0.026 | 0.077 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.104 | 0.083 | 0.140 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.025 | 0.013 | 0.052 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.120 | 0.099 | 0.154 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.044 | 0.030 | 0.085 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.109 | 0.086 | 0.160 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.032 | 0.018 | 0.075 | 40 |
| websocket | 64 B | roundtrips_per_second | 81,949.458 | 81,949.458 | 81,949.458 | 1 |
| websocket | 64 B | p50_us | 11.791 | 11.791 | 11.791 | 1 |
| websocket | 64 B | p99_us | 20.585 | 20.585 | 20.585 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 29,890.493 | 29,890.493 | 29,890.493 | 1 |
| websocket | 16 KiB | p50_us | 31.636 | 31.636 | 31.636 | 1 |
| websocket | 16 KiB | p99_us | 49.996 | 49.996 | 49.996 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,166.504 | 7,166.504 | 7,166.504 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 133.893 | 133.893 | 133.893 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 196.744 | 196.744 | 196.744 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.012 | 163.606 | 164.205 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.858 | 20.690 | 21.249 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.405 | 164.207 | 164.959 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.262 | 21.082 | 21.673 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.453 | 166.096 | 217.288 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.069 | 21.843 | 72.831 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
