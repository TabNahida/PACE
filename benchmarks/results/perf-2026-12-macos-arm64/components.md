| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 17.04 | 16.36-17.43 | 5 |
| await_chain | 78.00 | 74.37-80.15 | 5 |
| empty_poll | 11880.99 | 11834.43-11963.82 | 5 |
| yield | 4.49 | 4.40-4.59 | 5 |
| post | 5.82 | 5.60-6.14 | 5 |
| cross_thread_post | 6.68 | 6.61-6.80 | 5 |
| spawn_completion | 12.16 | 11.95-12.32 | 5 |
| zero_timer | 29.77 | 29.21-30.43 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
