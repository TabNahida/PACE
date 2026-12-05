| Component | Median ns/op | Min-max ns/op | Trials |
|---|---:|---:|---:|
| lazy_task | 14.05 | 13.44-18.34 | 5 |
| await_chain | 62.12 | 61.70-75.86 | 5 |
| empty_poll | 11818.52 | 11062.24-12035.48 | 5 |
| yield | 4.69 | 4.62-4.98 | 5 |
| post | 7.22 | 6.34-7.84 | 5 |
| cross_thread_post | 6.63 | 6.45-6.83 | 5 |
| spawn_completion | 18.03 | 17.45-18.58 | 5 |
| zero_timer | 27.83 | 27.63-28.18 | 5 |

Each op has the component-specific definition saved in the JSON report.
These are repeated batch averages, not per-operation latency percentiles.
