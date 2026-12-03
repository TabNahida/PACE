# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| http_gateway | failed | 6.1 | io_uring: warmup failed: connect: Connection refused |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-gateway | proxy / 1 worker / nginx | requests_per_second | 28,528.800 | 28,528.800 | 28,528.800 | 1 |
| http-gateway | proxy / 1 worker / nginx | p50_us | 1,093.420 | 1,093.420 | 1,093.420 | 1 |
| http-gateway | proxy / 1 worker / nginx | p99_us | 1,468.300 | 1,468.300 | 1,468.300 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
