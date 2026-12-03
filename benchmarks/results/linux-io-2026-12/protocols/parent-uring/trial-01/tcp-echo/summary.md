| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 84,423 | 84,423–84,423 | 98.06 | 110.33 | 121.61 | 280.51 |
| asio | 101,261 | 101,261–101,261 | 78.09 | 84.61 | 93.01 | 131.45 |
| libuv | 85,561 | 85,561–85,561 | 72.20 | 144.90 | 152.35 | 206.66 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.242 | 5.242–5.242 | /proc/self/status.VmHWM_KiB |
| asio | 4.793 | 4.793–4.793 | /proc/self/status.VmHWM_KiB |
| libuv | 4.586 | 4.586–4.586 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
