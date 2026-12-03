# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 8.4 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.057 | 0.041 | 0.222 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.011 | 0.045 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.066 | 0.042 | 0.116 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.015 | 0.006 | 0.048 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.085 | 0.062 | 0.138 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.019 | 0.079 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.070 | 0.053 | 0.107 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.026 | 0.012 | 0.045 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.154 | 0.098 | 0.312 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.053 | 0.015 | 0.126 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.133 | 0.087 | 0.214 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.038 | 0.009 | 0.074 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.156 | 0.100 | 0.287 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.057 | 0.020 | 0.087 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.135 | 0.093 | 0.252 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.041 | 0.014 | 0.090 | 40 |
| websocket | 64 B | roundtrips_per_second | 65,929.866 | 65,929.866 | 65,929.866 | 1 |
| websocket | 64 B | p50_us | 14.614 | 14.614 | 14.614 | 1 |
| websocket | 64 B | p99_us | 28.223 | 28.223 | 28.223 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 27,139.690 | 27,139.690 | 27,139.690 | 1 |
| websocket | 16 KiB | p50_us | 35.085 | 35.085 | 35.085 | 1 |
| websocket | 16 KiB | p99_us | 52.175 | 52.175 | 52.175 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,639.423 | 4,639.423 | 4,639.423 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 208.400 | 208.400 | 208.400 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 272.822 | 272.822 | 272.822 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.199 | 162.947 | 163.583 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.707 | 20.584 | 21.026 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.871 | 163.630 | 164.304 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.086 | 20.942 | 21.581 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.617 | 166.146 | 216.431 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.079 | 21.801 | 72.652 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
