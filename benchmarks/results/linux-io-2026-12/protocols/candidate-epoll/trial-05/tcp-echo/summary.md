| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 103,578 | 103,578–103,578 | 55.78 | 113.12 | 121.44 | 158.05 |
| asio | 82,384 | 82,384–82,384 | 95.43 | 105.33 | 121.45 | 181.88 |
| libuv | 91,860 | 91,860–91,860 | 69.32 | 139.15 | 145.36 | 194.78 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.277 | 5.277–5.277 | /proc/self/status.VmHWM_KiB |
| asio | 4.797 | 4.797–4.797 | /proc/self/status.VmHWM_KiB |
| libuv | 4.602 | 4.602–4.602 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
