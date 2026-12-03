| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 103,896 | 103,896–103,896 | 54.70 | 109.91 | 116.12 | 171.87 |
| asio | 103,436 | 103,436–103,436 | 76.50 | 82.25 | 93.53 | 128.24 |
| libuv | 92,802 | 92,802–92,802 | 70.14 | 140.47 | 146.68 | 231.68 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.316 | 5.316–5.316 | /proc/self/status.VmHWM_KiB |
| asio | 4.762 | 4.762–4.762 | /proc/self/status.VmHWM_KiB |
| libuv | 4.605 | 4.605–4.605 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
