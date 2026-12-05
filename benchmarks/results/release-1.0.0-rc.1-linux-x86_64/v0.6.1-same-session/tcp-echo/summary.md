| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 106,724 | 85,692–107,979 | 54.10 | 109.42 | 117.06 | 200.77 |
| asio | 102,010 | 85,806–105,431 | 77.38 | 84.32 | 92.85 | 155.10 |
| libuv | 89,310 | 86,549–92,474 | 69.83 | 138.58 | 145.12 | 239.45 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.109 | 5.090–5.156 | /proc/self/status.VmHWM_KiB |
| asio | 4.766 | 4.723–4.793 | /proc/self/status.VmHWM_KiB |
| libuv | 4.559 | 4.543–4.605 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

5 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
