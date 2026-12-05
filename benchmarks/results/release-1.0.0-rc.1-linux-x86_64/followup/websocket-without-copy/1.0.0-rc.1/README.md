# Baseline: source revision unavailable

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 29.5 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 78,315.870 | 72,559.502 | 81,908.697 | 5 |
| websocket | 64 B | p50_us | 12.205 | 11.816 | 13.278 | 5 |
| websocket | 64 B | p99_us | 21.972 | 19.929 | 28.047 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 29,401.126 | 27,066.226 | 30,555.412 | 5 |
| websocket | 16 KiB | p50_us | 32.409 | 30.992 | 34.598 | 5 |
| websocket | 16 KiB | p99_us | 51.083 | 50.248 | 68.425 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 6,988.066 | 6,842.460 | 7,282.700 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 137.664 | 132.886 | 140.727 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 186.142 | 179.459 | 204.731 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
