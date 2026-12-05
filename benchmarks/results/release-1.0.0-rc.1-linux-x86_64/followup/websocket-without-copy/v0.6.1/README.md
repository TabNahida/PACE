# Baseline: v0.6.1

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 29.1 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 81,298.317 | 75,652.434 | 84,863.911 | 5 |
| websocket | 64 B | p50_us | 11.923 | 11.436 | 12.428 | 5 |
| websocket | 64 B | p99_us | 19.105 | 17.529 | 29.614 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 30,695.009 | 29,350.022 | 31,849.546 | 5 |
| websocket | 16 KiB | p50_us | 30.919 | 29.366 | 32.219 | 5 |
| websocket | 16 KiB | p99_us | 48.822 | 45.771 | 50.024 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,172.360 | 6,739.544 | 7,368.997 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 134.710 | 131.444 | 142.891 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 182.527 | 173.578 | 194.857 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
