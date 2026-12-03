| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 104,376 | 104,376–104,376 | 54.95 | 110.93 | 116.85 | 168.79 |
| asio | 103,066 | 103,066–103,066 | 76.74 | 82.72 | 88.60 | 130.43 |
| libuv | 93,931 | 93,931–93,931 | 69.17 | 134.69 | 141.63 | 198.25 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.184 | 5.184–5.184 | /proc/self/status.VmHWM_KiB |
| asio | 4.785 | 4.785–4.785 | /proc/self/status.VmHWM_KiB |
| libuv | 4.590 | 4.590–4.590 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
