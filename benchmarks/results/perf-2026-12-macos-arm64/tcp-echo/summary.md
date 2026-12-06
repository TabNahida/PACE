| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 258,567 | 257,456–260,176 | 28.21 | 53.00 | 72.96 | 118.62 |
| asio | 199,545 | 198,824–200,244 | 37.96 | 63.12 | 78.42 | 129.67 |
| libuv | 261,433 | 259,359–262,317 | 28.17 | 52.08 | 71.46 | 128.50 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 6.516 | 6.500–6.516 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| asio | 6.422 | 6.422–6.422 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| libuv | 6.391 | 6.375–6.406 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

5 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
