| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 113,498 | 113,498–113,498 | 69.55 | 75.91 | 82.43 | 127.30 |
| asio | 90,131 | 90,131–90,131 | 93.40 | 102.58 | 114.28 | 158.57 |
| libuv | 89,643 | 89,643–89,643 | 69.55 | 139.12 | 145.90 | 204.28 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.383 | 5.383–5.383 | /proc/self/status.VmHWM_KiB |
| asio | 4.793 | 4.793–4.793 | /proc/self/status.VmHWM_KiB |
| libuv | 4.484 | 4.484–4.484 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
