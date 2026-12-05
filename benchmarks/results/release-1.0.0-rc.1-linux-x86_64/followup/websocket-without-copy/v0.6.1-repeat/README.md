# Baseline: v0.6.1

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 28.5 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 81,146.835 | 79,405.724 | 84,149.513 | 5 |
| websocket | 64 B | p50_us | 11.924 | 11.470 | 12.080 | 5 |
| websocket | 64 B | p99_us | 19.314 | 18.537 | 28.599 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 31,769.077 | 29,854.485 | 32,582.546 | 5 |
| websocket | 16 KiB | p50_us | 29.924 | 29.126 | 31.432 | 5 |
| websocket | 16 KiB | p99_us | 47.090 | 44.561 | 58.445 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,205.846 | 7,037.411 | 7,260.174 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 134.198 | 133.107 | 137.526 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 186.704 | 179.603 | 194.215 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
