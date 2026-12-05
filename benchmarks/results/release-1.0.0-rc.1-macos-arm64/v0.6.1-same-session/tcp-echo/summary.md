| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 237,351 | 235,679–237,831 | 30.83 | 56.67 | 81.17 | 123.12 |
| asio | 195,769 | 194,255–196,857 | 38.75 | 63.75 | 79.54 | 133.33 |
| libuv | 257,956 | 256,670–260,346 | 28.29 | 53.17 | 72.83 | 112.92 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 6.516 | 6.500–6.531 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| asio | 6.453 | 6.453–6.469 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |
| libuv | 6.438 | 6.422–6.453 | task_info(MACH_TASK_BASIC_INFO).resident_size_max_bytes |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

5 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
