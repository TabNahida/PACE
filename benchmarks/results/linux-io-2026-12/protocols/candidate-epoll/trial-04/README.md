# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.9 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.8 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.052 | 0.036 | 0.225 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.047 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.047 | 0.035 | 0.136 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.019 | 0.008 | 0.052 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.074 | 0.052 | 0.124 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.040 | 0.019 | 0.056 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.073 | 0.055 | 0.134 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.033 | 0.015 | 0.069 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.123 | 0.098 | 0.208 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.048 | 0.027 | 0.091 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.084 | 0.153 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.032 | 0.014 | 0.049 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.119 | 0.098 | 0.214 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.030 | 0.133 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.112 | 0.089 | 0.187 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.039 | 0.019 | 0.118 | 40 |
| websocket | 64 B | roundtrips_per_second | 75,388.007 | 75,388.007 | 75,388.007 | 1 |
| websocket | 64 B | p50_us | 12.822 | 12.822 | 12.822 | 1 |
| websocket | 64 B | p99_us | 22.283 | 22.283 | 22.283 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 28,251.437 | 28,251.437 | 28,251.437 | 1 |
| websocket | 16 KiB | p50_us | 33.600 | 33.600 | 33.600 | 1 |
| websocket | 16 KiB | p99_us | 51.589 | 51.589 | 51.589 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,169.782 | 7,169.782 | 7,169.782 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 134.050 | 134.050 | 134.050 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 188.427 | 188.427 | 188.427 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.361 | 164.065 | 164.455 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.848 | 20.715 | 21.305 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.830 | 164.547 | 165.201 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.360 | 21.269 | 21.932 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.218 | 166.666 | 218.766 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.364 | 22.181 | 72.498 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
