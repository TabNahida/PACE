| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 21.45 | 20.45-22.65 | 5 |
| await_chain | 157.72 | 156.35-159.82 | 5 |
| empty_poll | 484.29 | 480.84-487.55 | 5 |
| yield | 22.42 | 22.17-22.97 | 5 |
| post | 26.93 | 25.96-28.72 | 5 |
| cross_thread_post | 77.93 | 74.46-83.46 | 5 |
| spawn_completion | 31.77 | 30.19-33.34 | 5 |
| zero_timer | 100.55 | 99.98-101.17 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
