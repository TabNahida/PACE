# Baseline: source revision unavailable

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| http_close | ok | 11.0 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-close | tcp / length / peer close +0 ms | request_ms | 0.056 | 0.036 | 0.219 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.112 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.063 | 0.039 | 0.147 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.021 | 0.009 | 0.078 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.073 | 0.051 | 0.197 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.040 | 0.018 | 0.121 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.066 | 0.041 | 0.190 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.027 | 0.012 | 0.119 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.116 | 0.093 | 0.289 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.026 | 0.109 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.100 | 0.079 | 0.178 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.033 | 0.013 | 0.110 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.117 | 0.096 | 0.181 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.029 | 0.089 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.110 | 0.087 | 0.176 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.040 | 0.018 | 0.088 | 200 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
