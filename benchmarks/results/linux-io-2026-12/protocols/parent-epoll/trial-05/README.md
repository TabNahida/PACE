# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.4 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.8 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | epoll: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.052 | 0.036 | 0.102 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.037 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.050 | 0.035 | 0.095 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.063 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.077 | 0.052 | 0.155 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.043 | 0.020 | 0.067 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.063 | 0.048 | 0.110 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.014 | 0.047 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.134 | 0.103 | 0.242 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.051 | 0.028 | 0.103 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.084 | 0.171 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.030 | 0.014 | 0.041 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.125 | 0.103 | 0.170 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.048 | 0.031 | 0.082 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.112 | 0.090 | 0.161 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.033 | 0.019 | 0.053 | 40 |
| websocket | 64 B | roundtrips_per_second | 76,994.873 | 76,994.873 | 76,994.873 | 1 |
| websocket | 64 B | p50_us | 12.539 | 12.539 | 12.539 | 1 |
| websocket | 64 B | p99_us | 22.287 | 22.287 | 22.287 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 31,310.094 | 31,310.094 | 31,310.094 | 1 |
| websocket | 16 KiB | p50_us | 30.404 | 30.404 | 30.404 | 1 |
| websocket | 16 KiB | p99_us | 45.882 | 45.882 | 45.882 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,142.372 | 7,142.372 | 7,142.372 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 134.584 | 134.584 | 134.584 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 190.887 | 190.887 | 190.887 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.234 | 163.919 | 164.459 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.886 | 20.723 | 21.487 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.701 | 164.274 | 165.505 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.232 | 21.165 | 21.852 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.681 | 166.143 | 218.058 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.144 | 21.936 | 74.476 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
