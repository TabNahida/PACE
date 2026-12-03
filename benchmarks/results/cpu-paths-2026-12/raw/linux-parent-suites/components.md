| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 18.66 | 18.07-19.21 | 3 |
| await_chain | 154.78 | 150.02-157.50 | 3 |
| empty_poll | 484.75 | 483.52-490.82 | 3 |
| yield | 21.54 | 19.92-22.17 | 3 |
| post | 25.04 | 24.67-26.32 | 3 |
| cross_thread_post | 76.06 | 72.89-78.50 | 3 |
| spawn_completion | 46.06 | 43.91-46.14 | 3 |
| zero_timer | 97.74 | 97.06-97.87 | 3 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
