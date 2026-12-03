# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.5 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 6.3 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.055 | 0.039 | 0.102 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.029 | 0.013 | 0.044 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.055 | 0.037 | 0.115 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.018 | 0.007 | 0.041 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.054 | 0.165 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.042 | 0.020 | 0.127 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.067 | 0.051 | 0.122 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.027 | 0.013 | 0.045 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.129 | 0.104 | 0.218 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.028 | 0.100 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.107 | 0.085 | 0.215 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.026 | 0.011 | 0.052 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.130 | 0.108 | 0.204 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.033 | 0.106 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.108 | 0.088 | 0.145 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.035 | 0.015 | 0.065 | 40 |
| websocket | 64 B | roundtrips_per_second | 61,699.722 | 61,699.722 | 61,699.722 | 1 |
| websocket | 64 B | p50_us | 15.492 | 15.492 | 15.492 | 1 |
| websocket | 64 B | p99_us | 31.767 | 31.767 | 31.767 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 27,025.821 | 27,025.821 | 27,025.821 | 1 |
| websocket | 16 KiB | p50_us | 34.817 | 34.817 | 34.817 | 1 |
| websocket | 16 KiB | p99_us | 57.170 | 57.170 | 57.170 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,731.341 | 6,731.341 | 6,731.341 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 142.429 | 142.429 | 142.429 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 202.690 | 202.690 | 202.690 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.504 | 163.136 | 164.339 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.857 | 20.627 | 21.345 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.829 | 163.736 | 164.161 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.103 | 20.961 | 21.839 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.194 | 165.874 | 217.575 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 21.994 | 21.823 | 72.728 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
