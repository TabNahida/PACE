| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 114,111 | 114,111–114,111 | 68.34 | 76.08 | 117.03 | 152.82 |
| asio | 100,233 | 100,233–100,233 | 74.97 | 94.88 | 104.89 | 184.91 |
| libuv | 78,933 | 78,933–78,933 | 79.78 | 159.29 | 169.99 | 233.20 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.234 | 5.234–5.234 | /proc/self/status.VmHWM_KiB |
| asio | 4.805 | 4.805–4.805 | /proc/self/status.VmHWM_KiB |
| libuv | 4.562 | 4.562–4.562 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
