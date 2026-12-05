# Baseline: v1.0.0-rc.1-4-g919f2bb3

- Host: Apple M6, 12 logical CPUs, 16 GiB, macOS 27.2, on AC power, otherwise idle (macOS-27.2.1-arm64-arm-64bit, arm64, 12 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 10.9 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 105,255.772 | 105,129.993 | 105,523.171 | 5 |
| websocket | 64 B | p50_us | 9.083 | 9.042 | 9.125 | 5 |
| websocket | 64 B | p99_us | 15.834 | 15.583 | 16.042 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 56,963.062 | 56,650.849 | 57,092.362 | 5 |
| websocket | 16 KiB | p50_us | 16.917 | 16.875 | 17.000 | 5 |
| websocket | 16 KiB | p99_us | 22.084 | 22.041 | 22.750 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 23,323.315 | 23,201.957 | 23,479.274 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 41.625 | 41.542 | 41.750 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 54.166 | 52.166 | 69.084 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
