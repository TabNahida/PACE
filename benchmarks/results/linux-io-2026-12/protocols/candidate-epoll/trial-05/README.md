# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.6 |  |
| http_close | ok | 2.2 |  |
| websocket | ok | 5.8 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | epoll: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.036 | 0.189 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.026 | 0.012 | 0.044 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.050 | 0.038 | 0.100 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.009 | 0.045 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.080 | 0.054 | 0.162 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.044 | 0.019 | 0.063 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.069 | 0.053 | 0.133 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.015 | 0.065 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.119 | 0.095 | 0.215 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.026 | 0.079 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.104 | 0.082 | 0.171 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.031 | 0.014 | 0.070 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.122 | 0.101 | 0.184 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.051 | 0.031 | 0.064 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.113 | 0.090 | 0.150 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.035 | 0.019 | 0.079 | 40 |
| websocket | 64 B | roundtrips_per_second | 79,999.220 | 79,999.220 | 79,999.220 | 1 |
| websocket | 64 B | p50_us | 12.164 | 12.164 | 12.164 | 1 |
| websocket | 64 B | p99_us | 18.483 | 18.483 | 18.483 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 29,570.070 | 29,570.070 | 29,570.070 | 1 |
| websocket | 16 KiB | p50_us | 31.920 | 31.920 | 31.920 | 1 |
| websocket | 16 KiB | p99_us | 49.852 | 49.852 | 49.852 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,152.317 | 7,152.317 | 7,152.317 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 135.088 | 135.088 | 135.088 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 180.281 | 180.281 | 180.281 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.130 | 163.893 | 164.528 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.939 | 20.798 | 21.470 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.704 | 164.195 | 165.351 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.343 | 21.235 | 21.967 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.383 | 166.736 | 218.932 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.358 | 22.182 | 73.251 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
