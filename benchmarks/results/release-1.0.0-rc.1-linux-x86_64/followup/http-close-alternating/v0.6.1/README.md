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
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.035 | 0.139 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.027 | 0.011 | 0.073 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.057 | 0.034 | 0.158 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.020 | 0.008 | 0.097 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.069 | 0.046 | 0.168 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.037 | 0.016 | 0.087 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.058 | 0.037 | 0.140 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.022 | 0.010 | 0.073 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.364 | 0.315 | 0.543 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.108 | 0.073 | 0.193 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.344 | 0.309 | 0.522 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.098 | 0.074 | 0.260 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.350 | 0.302 | 1.401 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.107 | 0.075 | 0.216 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.348 | 0.311 | 0.506 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.102 | 0.077 | 0.162 | 200 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
