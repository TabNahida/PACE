# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 6.1 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.054 | 0.038 | 0.099 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.041 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.036 | 0.124 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.017 | 0.007 | 0.029 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.078 | 0.054 | 0.125 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.020 | 0.062 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.070 | 0.053 | 0.117 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.013 | 0.076 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.126 | 0.101 | 0.307 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.044 | 0.027 | 0.214 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.109 | 0.088 | 0.143 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.027 | 0.011 | 0.049 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.129 | 0.108 | 0.274 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.048 | 0.033 | 0.148 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.114 | 0.090 | 0.161 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.032 | 0.016 | 0.049 | 40 |
| websocket | 64 B | roundtrips_per_second | 62,577.916 | 62,577.916 | 62,577.916 | 1 |
| websocket | 64 B | p50_us | 15.506 | 15.506 | 15.506 | 1 |
| websocket | 64 B | p99_us | 26.076 | 26.076 | 26.076 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 28,706.465 | 28,706.465 | 28,706.465 | 1 |
| websocket | 16 KiB | p50_us | 32.784 | 32.784 | 32.784 | 1 |
| websocket | 16 KiB | p99_us | 55.612 | 55.612 | 55.612 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,886.225 | 6,886.225 | 6,886.225 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 140.278 | 140.278 | 140.278 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 193.106 | 193.106 | 193.106 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.132 | 162.365 | 164.757 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.747 | 20.630 | 21.429 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.464 | 163.079 | 163.762 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.143 | 21.064 | 22.061 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 165.795 | 165.452 | 216.549 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.242 | 22.063 | 74.277 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
