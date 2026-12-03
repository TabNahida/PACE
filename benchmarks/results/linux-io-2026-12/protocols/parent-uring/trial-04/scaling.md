# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 99,249 | 99,249-99,249 | 79.48 | 98.77 |
| caller | 1 | 99,635 | 99,635-99,635 | 79.03 | 99.49 |
| external | 1 | 99,037 | 99,037-99,037 | 79.62 | 99.94 |
| runtime | 2 | 173,960 | 173,960-173,960 | 45.30 | 58.88 |
| caller | 2 | 147,901 | 147,901-147,901 | 46.12 | 85.06 |
| external | 2 | 166,672 | 166,672-166,672 | 46.41 | 64.90 |
| runtime | 4 | 178,531 | 178,531-178,531 | 36.52 | 57.44 |
| caller | 4 | 184,562 | 184,562-184,562 | 43.79 | 54.18 |
| external | 4 | 161,499 | 161,499-161,499 | 44.81 | 60.62 |
| runtime | 8 | 161,491 | 161,491-161,491 | 46.12 | 62.45 |
| caller | 8 | 149,575 | 149,575-149,575 | 50.16 | 66.54 |
| external | 8 | 142,270 | 142,270-142,270 | 45.49 | 65.61 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.255 | 0.131 | 0.386 | 17.417 | 0.213 |
| caller | 1 | 0.108 | 0.003 | 0.110 | 16.768 | 0.088 |
| external | 1 | 0.103 | 0.092 | 0.195 | 17.342 | 0.177 |
| runtime | 2 | 0.181 | 0.204 | 0.384 | 10.017 | 0.210 |
| caller | 2 | 0.151 | 0.179 | 0.330 | 10.177 | 0.192 |
| external | 2 | 0.151 | 0.154 | 0.306 | 12.708 | 0.237 |
| runtime | 4 | 0.214 | 0.288 | 0.502 | 8.811 | 0.242 |
| caller | 4 | 0.266 | 0.276 | 0.542 | 8.856 | 0.224 |
| external | 4 | 0.205 | 0.407 | 0.612 | 10.159 | 0.241 |
| runtime | 8 | 0.448 | 0.560 | 1.008 | 11.161 | 0.298 |
| caller | 8 | 0.365 | 0.437 | 0.803 | 11.786 | 0.345 |
| external | 8 | 0.392 | 0.578 | 0.970 | 10.827 | 0.318 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
