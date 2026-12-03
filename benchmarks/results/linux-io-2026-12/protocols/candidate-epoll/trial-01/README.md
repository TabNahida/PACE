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
| http_gateway | failed | 0.2 | epoll: warmup failed: connect: Connection refused |
| scaling | ok | 1.6 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.051 | 0.036 | 0.217 | 40 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.012 | 0.041 | 40 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.056 | 0.040 | 0.117 | 40 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.022 | 0.009 | 0.050 | 40 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.073 | 0.052 | 0.173 | 40 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.040 | 0.019 | 0.059 | 40 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.070 | 0.053 | 0.108 | 40 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.031 | 0.015 | 0.053 | 40 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.123 | 0.099 | 0.213 | 40 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.048 | 0.027 | 0.093 | 40 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.105 | 0.083 | 0.167 | 40 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.035 | 0.014 | 0.088 | 40 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.124 | 0.102 | 0.157 | 40 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.031 | 0.083 | 40 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.115 | 0.091 | 0.157 | 40 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.036 | 0.019 | 0.063 | 40 |
| websocket | 64 B | roundtrips_per_second | 72,384.435 | 72,384.435 | 72,384.435 | 1 |
| websocket | 64 B | p50_us | 13.399 | 13.399 | 13.399 | 1 |
| websocket | 64 B | p99_us | 22.512 | 22.512 | 22.512 | 1 |
| websocket | 16 KiB | roundtrips_per_second | 29,722.853 | 29,722.853 | 29,722.853 | 1 |
| websocket | 16 KiB | p50_us | 31.686 | 31.686 | 31.686 | 1 |
| websocket | 16 KiB | p99_us | 50.983 | 50.983 | 50.983 | 1 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,044.924 | 7,044.924 | 7,044.924 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 135.893 | 135.893 | 135.893 | 1 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 193.618 | 193.618 | 193.618 | 1 |
| protocol-multiplex | h2 / 1 handlers | batch_ms | 164.295 | 163.692 | 164.586 | 10 |
| protocol-multiplex | h2 / 8 handlers | batch_ms | 20.878 | 20.765 | 21.438 | 10 |
| protocol-multiplex | h2tls / 1 handlers | batch_ms | 164.564 | 164.105 | 165.356 | 10 |
| protocol-multiplex | h2tls / 8 handlers | batch_ms | 21.347 | 21.269 | 21.898 | 10 |
| protocol-multiplex | h3 / 1 handlers | batch_ms | 167.061 | 166.763 | 217.801 | 10 |
| protocol-multiplex | h3 / 8 handlers | batch_ms | 22.370 | 22.065 | 72.690 | 10 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
