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
| http-close | tcp / length / peer close +0 ms | request_ms | 0.060 | 0.038 | 0.222 | 200 |
| http-close | tcp / length / peer close +0 ms | after_response_written_ms | 0.028 | 0.012 | 0.067 | 200 |
| http-close | tcp / length / peer close +10 ms | request_ms | 0.061 | 0.040 | 0.144 | 200 |
| http-close | tcp / length / peer close +10 ms | after_response_written_ms | 0.022 | 0.009 | 0.083 | 200 |
| http-close | tcp / chunked / peer close +0 ms | request_ms | 0.076 | 0.053 | 0.194 | 200 |
| http-close | tcp / chunked / peer close +0 ms | after_response_written_ms | 0.041 | 0.019 | 0.098 | 200 |
| http-close | tcp / chunked / peer close +10 ms | request_ms | 0.069 | 0.040 | 0.272 | 200 |
| http-close | tcp / chunked / peer close +10 ms | after_response_written_ms | 0.026 | 0.012 | 0.151 | 200 |
| http-close | tls / length / peer close +0 ms | request_ms | 0.116 | 0.093 | 0.259 | 200 |
| http-close | tls / length / peer close +0 ms | after_response_written_ms | 0.046 | 0.025 | 0.096 | 200 |
| http-close | tls / length / peer close +10 ms | request_ms | 0.103 | 0.080 | 0.187 | 200 |
| http-close | tls / length / peer close +10 ms | after_response_written_ms | 0.034 | 0.014 | 0.078 | 200 |
| http-close | tls / chunked / peer close +0 ms | request_ms | 0.118 | 0.096 | 0.236 | 200 |
| http-close | tls / chunked / peer close +0 ms | after_response_written_ms | 0.050 | 0.030 | 0.116 | 200 |
| http-close | tls / chunked / peer close +10 ms | request_ms | 0.109 | 0.086 | 0.183 | 200 |
| http-close | tls / chunked / peer close +10 ms | after_response_written_ms | 0.039 | 0.018 | 0.067 | 200 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
