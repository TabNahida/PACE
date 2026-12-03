| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 106,710 | 106,710–106,710 | 54.40 | 110.27 | 116.57 | 162.45 |
| asio | 102,559 | 102,559–102,559 | 76.97 | 83.02 | 92.00 | 149.25 |
| libuv | 94,521 | 94,521–94,521 | 69.40 | 139.08 | 145.19 | 207.52 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.277 | 5.277–5.277 | /proc/self/status.VmHWM_KiB |
| asio | 4.727 | 4.727–4.727 | /proc/self/status.VmHWM_KiB |
| libuv | 4.539 | 4.539–4.539 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
