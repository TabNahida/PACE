| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 19.25 | 18.45-19.99 | 5 |
| await_chain | 148.23 | 145.96-159.99 | 5 |
| empty_poll | 493.16 | 487.27-500.62 | 5 |
| yield | 20.82 | 20.33-21.67 | 5 |
| post | 23.76 | 22.75-26.36 | 5 |
| cross_thread_post | 76.38 | 72.05-79.35 | 5 |
| spawn_completion | 46.10 | 45.33-46.71 | 5 |
| zero_timer | 96.41 | 93.96-97.25 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
