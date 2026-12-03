# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| tcp_echo | ok | 1.6 |  |
| http_close | ok | 2.3 |  |
| websocket | ok | 6.3 |  |
| protocol_multiplex | ok | 5.9 |  |
| http_gateway | failed | 0.2 | io_uring: warmup failed: connect: Connection refused |
| scaling | ok | 1.7 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.055 | 0.040 | 0.094 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.013 | 0.038 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.050 | 0.036 | 0.099 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.014 | 0.007 | 0.039 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.075 | 0.054 | 0.125 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.020 | 0.064 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.067 | 0.050 | 0.114 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.027 | 0.013 | 0.045 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.128 | 0.103 | 0.198 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.049 | 0.028 | 0.081 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.107 | 0.087 | 0.160 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.027 | 0.011 | 0.052 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.122 | 0.103 | 0.191 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.046 | 0.031 | 0.109 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.116 | 0.094 | 0.226 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.030 | 0.017 | 0.048 | 40 |
| websocket | 64 B | roundtrips_per_second | 62,237.105 | 62,237.105 | 62,237.105 | 1 |
| websocket | 64 B | p50_us | 15.524 | 15.524 | 15.524 | 1 |
| websocket | 64 B | p99_us | 30.038 | 30.038 | 30.038 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 25,394.995 | 25,394.995 | 25,394.995 | 1 |
| websocket | 16 KiB | p50_us | 37.488 | 37.488 | 37.488 | 1 |
| websocket | 16 KiB | p99_us | 54.318 | 54.318 | 54.318 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,852.496 | 6,852.496 | 6,852.496 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 139.349 | 139.349 | 139.349 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 200.104 | 200.104 | 200.104 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 162.984 | 162.684 | 163.330 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.789 | 20.630 | 21.379 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 163.555 | 163.376 | 164.096 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.258 | 21.106 | 21.636 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 166.052 | 165.788 | 218.652 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.188 | 22.034 | 72.919 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
