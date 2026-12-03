| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 16.11 | 15.71-16.57 | 3 |
| await_chain | 73.85 | 72.37-76.33 | 3 |
| empty_poll | 11924.38 | 11803.05-11977.52 | 3 |
| yield | 4.77 | 4.69-4.96 | 3 |
| post | 5.72 | 5.72-5.78 | 3 |
| cross_thread_post | 6.51 | 6.21-6.65 | 3 |
| spawn_completion | 11.70 | 11.67-12.00 | 3 |
| zero_timer | 29.61 | 28.80-29.80 | 3 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
