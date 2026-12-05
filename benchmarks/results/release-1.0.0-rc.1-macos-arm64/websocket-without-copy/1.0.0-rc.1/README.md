# Baseline: v1.0.0-rc.1-4-g919f2bb3

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 11.1 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 104,286.569 | 96,742.674 | 105,183.747 | 5 |
| websocket | 64 B | p50_us | 9.166 | 9.083 | 9.167 | 5 |
| websocket | 64 B | p99_us | 16.042 | 15.959 | 23.084 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 56,951.536 | 55,894.281 | 57,211.193 | 5 |
| websocket | 16 KiB | p50_us | 16.917 | 16.834 | 17.000 | 5 |
| websocket | 16 KiB | p99_us | 22.250 | 22.084 | 25.875 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 23,742.725 | 23,623.165 | 23,823.789 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 40.834 | 40.500 | 41.334 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 55.125 | 52.917 | 71.666 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
