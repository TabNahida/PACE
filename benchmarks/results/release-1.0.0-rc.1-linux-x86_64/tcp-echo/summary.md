| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 107,780 | 103,251–110,653 | 53.48 | 107.60 | 113.83 | 159.41 |
| asio | 105,682 | 84,238–105,996 | 74.81 | 80.88 | 87.45 | 142.82 |
| libuv | 92,382 | 89,912–93,541 | 69.65 | 138.46 | 144.14 | 222.12 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.285 | 5.230–5.348 | /proc/self/status.VmHWM_KiB |
| asio | 4.809 | 4.734–4.832 | /proc/self/status.VmHWM_KiB |
| libuv | 4.551 | 4.480–4.562 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

5 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
