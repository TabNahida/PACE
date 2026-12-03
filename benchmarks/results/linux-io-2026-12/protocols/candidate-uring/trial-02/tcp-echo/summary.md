| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 113,030 | 113,030–113,030 | 69.77 | 76.25 | 82.13 | 186.42 |
| asio | 104,298 | 104,298–104,298 | 75.68 | 82.13 | 90.64 | 130.61 |
| libuv | 82,922 | 82,922–82,922 | 72.22 | 151.41 | 186.09 | 260.57 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.348 | 5.348–5.348 | /proc/self/status.VmHWM_KiB |
| asio | 4.805 | 4.805–4.805 | /proc/self/status.VmHWM_KiB |
| libuv | 4.559 | 4.559–4.559 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
