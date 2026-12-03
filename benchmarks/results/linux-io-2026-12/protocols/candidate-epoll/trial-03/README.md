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
| http-close | tcp / length / peer close +0 ms | request_ms | 0.052 | 0.036 | 0.097 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.038 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.053 | 0.037 | 0.118 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.009 | 0.046 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.086 | 0.060 | 0.138 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.046 | 0.022 | 0.063 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.069 | 0.052 | 0.112 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.015 | 0.048 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.136 | 0.103 | 0.217 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.049 | 0.028 | 0.098 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.107 | 0.085 | 0.158 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.032 | 0.014 | 0.079 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.129 | 0.105 | 0.187 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.054 | 0.033 | 0.105 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.112 | 0.089 | 0.159 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.039 | 0.019 | 0.067 | 40 |
| websocket | 64 B | roundtrips_per_second | 77,769.591 | 77,769.591 | 77,769.591 | 1 |
| websocket | 64 B | p50_us | 12.384 | 12.384 | 12.384 | 1 |
| websocket | 64 B | p99_us | 27.765 | 27.765 | 27.765 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 30,392.077 | 30,392.077 | 30,392.077 | 1 |
| websocket | 16 KiB | p50_us | 31.154 | 31.154 | 31.154 | 1 |
| websocket | 16 KiB | p99_us | 48.887 | 48.887 | 48.887 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,114.215 | 7,114.215 | 7,114.215 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 135.502 | 135.502 | 135.502 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 187.227 | 187.227 | 187.227 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.309 | 163.412 | 166.262 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.915 | 20.807 | 21.555 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.623 | 164.373 | 165.075 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.301 | 21.244 | 21.786 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.567 | 166.069 | 218.480 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.192 | 21.991 | 74.275 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
