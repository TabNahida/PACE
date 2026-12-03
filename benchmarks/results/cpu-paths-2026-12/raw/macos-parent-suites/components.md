| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 14.52 | 13.73-15.82 | 3 |
| await_chain | 65.90 | 65.86-66.91 | 3 |
| empty_poll | 11928.36 | 11587.08-11967.36 | 3 |
| yield | 5.12 | 4.85-5.16 | 3 |
| post | 5.36 | 5.29-5.69 | 3 |
| cross_thread_post | 6.40 | 6.37-6.41 | 3 |
| spawn_completion | 18.17 | 18.15-19.11 | 3 |
| zero_timer | 27.96 | 27.92-28.08 | 3 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
