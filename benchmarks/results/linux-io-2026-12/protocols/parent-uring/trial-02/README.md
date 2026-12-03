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
| http_gateway | failed | 0.2 | nginx: warmup failed: non-200 response |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.054 | 0.038 | 0.102 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.036 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.048 | 0.036 | 0.079 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.013 | 0.007 | 0.022 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.055 | 0.136 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.042 | 0.020 | 0.079 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.068 | 0.053 | 0.124 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.013 | 0.030 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.126 | 0.102 | 0.233 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.047 | 0.028 | 0.088 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.100 | 0.081 | 0.145 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.029 | 0.010 | 0.060 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.126 | 0.107 | 0.296 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.032 | 0.104 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.116 | 0.093 | 0.174 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.038 | 0.016 | 0.078 | 40 |
| websocket | 64 B | roundtrips_per_second | 56,174.414 | 56,174.414 | 56,174.414 | 1 |
| websocket | 64 B | p50_us | 17.239 | 17.239 | 17.239 | 1 |
| websocket | 64 B | p99_us | 28.726 | 28.726 | 28.726 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 28,247.360 | 28,247.360 | 28,247.360 | 1 |
| websocket | 16 KiB | p50_us | 33.527 | 33.527 | 33.527 | 1 |
| websocket | 16 KiB | p99_us | 50.935 | 50.935 | 50.935 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,932.708 | 6,932.708 | 6,932.708 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 138.659 | 138.659 | 138.659 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 190.770 | 190.770 | 190.770 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.325 | 162.942 | 163.612 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.779 | 20.586 | 20.955 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.665 | 163.328 | 164.481 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.165 | 20.981 | 21.392 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.705 | 165.927 | 217.542 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 21.933 | 21.830 | 74.244 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
