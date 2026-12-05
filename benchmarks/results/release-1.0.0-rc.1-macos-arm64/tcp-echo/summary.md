| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 237,246 | 235,712–237,674 | 30.75 | 56.38 | 80.58 | 119.25 |
| asio | 195,289 | 193,490–197,368 | 38.96 | 63.88 | 79.29 | 123.38 |
| libuv | 258,486 | 256,313–259,889 | 28.29 | 52.42 | 72.21 | 118.00 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 6.500 | 6.500–6.516 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| asio | 6.406 | 6.406–6.438 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| libuv | 6.391 | 6.359–6.406 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

5 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
