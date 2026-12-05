# Baseline: source revision unavailable

- Host: Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle (Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41, x86_64, 16 logical CPUs)
- Repeats per workload: 5
- Values are the median of all trials, with min–max spread; raw records are in `raw/` and the runner-owned files next to this summary.

## Suites

| Suite | Status | Seconds | Note |
|:--|:--|--:|:--|
| websocket | ok | 29.3 |  |

## Directly measured workloads

| Suite | Workload | Metric | Median | Min | Max | Samples |
|:--|:--|:--|--:|--:|--:|--:|
| websocket | 64 B | roundtrips_per_second | 81,029.672 | 77,478.289 | 82,899.883 | 5 |
| websocket | 64 B | p50_us | 11.901 | 11.568 | 12.491 | 5 |
| websocket | 64 B | p99_us | 20.528 | 19.099 | 27.398 | 5 |
| websocket | 16 KiB | roundtrips_per_second | 29,070.738 | 27,671.385 | 30,109.427 | 5 |
| websocket | 16 KiB | p50_us | 32.693 | 31.167 | 34.358 | 5 |
| websocket | 16 KiB | p99_us | 52.324 | 48.542 | 63.126 | 5 |
| websocket | 16 KiB / 1 KiB fragments | roundtrips_per_second | 7,057.488 | 6,964.631 | 7,219.437 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p50_us | 137.100 | 134.115 | 138.880 | 5 |
| websocket | 16 KiB / 1 KiB fragments | p99_us | 188.257 | 180.151 | 199.525 | 5 |

TCP echo, components and scaling keep their own reports (`tcp-echo/`, `components.json`, `scaling.json`), written by the existing runners.
