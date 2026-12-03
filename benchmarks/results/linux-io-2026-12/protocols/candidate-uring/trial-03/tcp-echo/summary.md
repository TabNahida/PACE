| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 87,317 | 87,317–87,317 | 90.09 | 99.54 | 109.85 | 204.43 |
| asio | 102,530 | 102,530–102,530 | 76.90 | 83.98 | 90.19 | 219.19 |
| libuv | 75,187 | 75,187–75,187 | 89.99 | 180.66 | 190.70 | 248.62 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.422 | 5.422–5.422 | /proc/self/status.VmHWM_KiB |
| asio | 4.789 | 4.789–4.789 | /proc/self/status.VmHWM_KiB |
| libuv | 4.539 | 4.539–4.539 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
