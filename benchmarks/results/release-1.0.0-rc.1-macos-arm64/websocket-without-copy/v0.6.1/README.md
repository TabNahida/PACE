# Baseline: v0.6.1-dirty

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
| websocket | 64 B | roundtrips_per_second | 104,818.476 | 104,016.256 | 104,955.962 | 5 |
| websocket | 64 B | p50_us | 9.083 | 9.083 | 9.125 | 5 |
| websocket | 64 B | p99_us | 16.125 | 16.000 | 16.666 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 56,903.492 | 56,766.348 | 57,010.981 | 5 |
| websocket | 16 KiB | p50_us | 16.875 | 16.792 | 16.917 | 5 |
| websocket | 16 KiB | p99_us | 22.458 | 22.292 | 22.834 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 22,777.240 | 22,553.168 | 22,904.426 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 42.750 | 42.709 | 42.958 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 56.541 | 53.958 | 61.708 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
