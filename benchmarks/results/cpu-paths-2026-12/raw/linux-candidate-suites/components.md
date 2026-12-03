| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 23.12 | 22.94-23.82 | 3 |
| await_chain | 158.54 | 155.56-159.61 | 3 |
| empty_poll | 492.13 | 482.52-493.80 | 3 |
| yield | 20.30 | 19.94-20.75 | 3 |
| post | 25.22 | 25.01-25.38 | 3 |
| cross_thread_post | 73.21 | 72.43-74.41 | 3 |
| spawn_completion | 30.34 | 30.32-32.80 | 3 |
| zero_timer | 99.41 | 98.18-106.92 | 3 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
