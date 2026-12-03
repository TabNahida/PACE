| Backend | Requests/s (median) | Min–max requests/s | p50 µs¹ | p95 µs¹ | p99 µs¹ | Max µs¹ |
|---|---:|---:|---:|---:|---:|---:|
| pace | 104,198 | 104,198–104,198 | 55.01 | 110.94 | 119.01 | 186.91 |
| asio | 104,452 | 104,452–104,452 | 75.71 | 81.78 | 87.53 | 105.24 |
| libuv | 86,766 | 86,766–86,766 | 71.22 | 142.80 | 150.04 | 204.76 |

¹ Median of each trial's percentile or maximum; not pooled percentiles or the overall worst request. JSON preserves every metric's min/max across trials.

| Backend | Whole-process peak memory MiB (median) | Min–max MiB | OS source |
|---|---:|---:|---|
| pace | 5.348 | 5.348–5.348 | /proc/self/status.VmHWM_KiB |
| asio | 4.789 | 4.789–4.789 | /proc/self/status.VmHWM_KiB |
| libuv | 4.605 | 4.605–4.605 | /proc/self/status.VmHWM_KiB |

Peak RSS/working set includes the server, identical blocking clients and stored latency samples. It includes startup/warmup and is read after shutdown, before result aggregation. Version 2 measures the current process image; unsupported providers report n/a, never zero. Linux VmHWM accounting is approximate. This does not isolate library footprint; compare only the same workload and OS.

1 trials per backend; one server thread; 8 persistent connections; 64-byte payload; one outstanding request per connection; 5000 measured + 500 warmup requests per connection per trial.

Loopback results describe this workload on this machine, not general superiority or multicore/HTTP performance.

Environment and commands: `environment.json`. Every run: `raw.jsonl`.
