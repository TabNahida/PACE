| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 19.23 | 18.14-21.27 | 5 |
| await_chain | 148.34 | 146.26-149.55 | 5 |
| empty_poll | 487.38 | 485.54-489.45 | 5 |
| yield | 19.95 | 19.21-21.86 | 5 |
| post | 23.06 | 22.85-24.38 | 5 |
| cross_thread_post | 73.59 | 72.73-110.94 | 5 |
| spawn_completion | 46.04 | 44.72-47.59 | 5 |
| zero_timer | 95.01 | 94.02-95.71 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
