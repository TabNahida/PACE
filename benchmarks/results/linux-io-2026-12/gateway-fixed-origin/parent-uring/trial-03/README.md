# Baseline: None

- Host: idle Linux performance host (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 1
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| http_gateway | failed | 5.6 | io_uring: warmup failed: connect: Connection refused |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| http-gateway | proxy / 1 worker / nginx | requests_per_second | 30,667.400 | 30,667.400 | 30,667.400 | 1 |
| http-gateway | proxy / 1 worker / nginx | p50_us | 1,036.110 | 1,036.110 | 1,036.110 | 1 |
| http-gateway | proxy / 1 worker / nginx | p99_us | 1,205.240 | 1,205.240 | 1,205.240 | 1 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
