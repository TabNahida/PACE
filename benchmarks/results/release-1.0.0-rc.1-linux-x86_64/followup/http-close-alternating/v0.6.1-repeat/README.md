# Baseline: v0.6.1

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| http_close | ok | 11.5 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.057 | 0.034 | 0.118 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.011 | 0.068 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.057 | 0.036 | 0.138 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.069 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.070 | 0.045 | 0.151 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.037 | 0.016 | 0.118 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.059 | 0.037 | 0.132 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.024 | 0.010 | 0.067 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.355 | 0.295 | 0.559 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.101 | 0.070 | 0.167 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.336 | 0.300 | 0.463 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.095 | 0.072 | 0.168 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.344 | 0.308 | 0.468 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.107 | 0.076 | 0.155 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.339 | 0.307 | 0.456 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.101 | 0.076 | 0.183 | 200 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
