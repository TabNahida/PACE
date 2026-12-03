| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 100,123 | 100,123–100,123 | 54.86 | 110.34 | 116.07 | 161.34 |
| asio | 100,927 | 100,927–100,927 | 78.17 | 85.18 | 94.33 | 162.37 |
| libuv | 95,014 | 95,014–95,014 | 69.45 | 139.16 | 145.03 | 181.99 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.293 | 5.293–5.293 | /proc/self/status.VmHWM_KiB |
| asio | 4.793 | 4.793–4.793 | /proc/self/status.VmHWM_KiB |
| libuv | 4.590 | 4.590–4.590 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
