# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 96,169 | 96,169-96,169 | 82.17 | 98.24 |
| caller | 1 | 97,536 | 97,536-97,536 | 81.06 | 94.75 |
| external | 1 | 100,425 | 100,425-100,425 | 79.08 | 91.64 |
| runtime | 2 | 168,454 | 168,454-168,454 | 45.48 | 59.34 |
| caller | 2 | 149,909 | 149,909-149,909 | 46.24 | 69.85 |
| external | 2 | 163,385 | 163,385-163,385 | 47.74 | 59.67 |
| runtime | 4 | 163,046 | 163,046-163,046 | 37.47 | 58.87 |
| caller | 4 | 169,119 | 169,119-169,119 | 41.38 | 61.88 |
| external | 4 | 161,252 | 161,252-161,252 | 45.04 | 56.95 |
| runtime | 8 | 150,209 | 150,209-150,209 | 45.03 | 61.07 |
| caller | 8 | 152,867 | 152,867-152,867 | 46.72 | 64.30 |
| external | 8 | 158,357 | 158,357-158,357 | 43.66 | 59.55 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.161 | 0.187 | 0.349 | 18.069 | 0.230 |
| caller | 1 | 0.097 | 0.002 | 0.099 | 17.297 | 0.088 |
| external | 1 | 0.099 | 0.141 | 0.240 | 17.056 | 0.166 |
| runtime | 2 | 0.210 | 0.156 | 0.366 | 10.133 | 0.261 |
| caller | 2 | 0.137 | 0.145 | 0.282 | 10.838 | 0.172 |
| external | 2 | 0.149 | 0.222 | 0.371 | 10.364 | 0.219 |
| runtime | 4 | 0.203 | 0.396 | 0.599 | 10.095 | 0.257 |
| caller | 4 | 0.251 | 0.278 | 0.529 | 10.376 | 0.237 |
| external | 4 | 0.243 | 0.266 | 0.509 | 10.443 | 0.240 |
| runtime | 8 | 0.334 | 0.447 | 0.781 | 11.861 | 0.315 |
| caller | 8 | 0.338 | 0.515 | 0.852 | 11.792 | 0.262 |
| external | 8 | 0.377 | 0.526 | 0.903 | 10.963 | 0.294 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
