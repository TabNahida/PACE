| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 15.68 | 15.24-18.47 | 5 |
| await_chain | 71.75 | 69.56-92.49 | 5 |
| empty_poll | 11803.16 | 11788.41-11983.34 | 5 |
| yield | 4.65 | 4.62-4.67 | 5 |
| post | 5.70 | 5.51-5.92 | 5 |
| cross_thread_post | 6.54 | 6.33-6.91 | 5 |
| spawn_completion | 11.08 | 10.92-11.41 | 5 |
| zero_timer | 28.02 | 27.97-28.14 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
