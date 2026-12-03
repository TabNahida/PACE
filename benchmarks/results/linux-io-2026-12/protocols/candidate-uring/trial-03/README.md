# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.7 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 8.8 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.041 | 0.211 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.011 | 0.046 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.056 | 0.040 | 0.105 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.015 | 0.006 | 0.062 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.082 | 0.059 | 0.156 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.040 | 0.018 | 0.078 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.075 | 0.059 | 0.132 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.028 | 0.012 | 0.047 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.152 | 0.098 | 0.250 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.062 | 0.015 | 0.119 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.139 | 0.091 | 0.219 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.036 | 0.010 | 0.081 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.156 | 0.103 | 0.229 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.058 | 0.021 | 0.136 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.147 | 0.096 | 0.238 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.056 | 0.015 | 0.156 | 40 |
| websocket | 64 B | roundtrips_per_second | 64,429.963 | 64,429.963 | 64,429.963 | 1 |
| websocket | 64 B | p50_us | 15.056 | 15.056 | 15.056 | 1 |
| websocket | 64 B | p99_us | 24.598 | 24.598 | 24.598 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 27,415.050 | 27,415.050 | 27,415.050 | 1 |
| websocket | 16 KiB | p50_us | 34.596 | 34.596 | 34.596 | 1 |
| websocket | 16 KiB | p99_us | 51.695 | 51.695 | 51.695 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 4,359.436 | 4,359.436 | 4,359.436 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 222.325 | 222.325 | 222.325 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 281.546 | 281.546 | 281.546 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 163.387 | 162.884 | 163.846 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.793 | 20.681 | 21.454 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.892 | 163.673 | 164.609 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.318 | 21.097 | 21.552 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.727 | 166.168 | 218.987 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.153 | 21.889 | 73.881 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
