# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 104,237 | 104,237-104,237 | 53.85 | 114.53 |
| caller | 1 | 102,858 | 102,858-102,858 | 54.32 | 116.19 |
| external | 1 | 105,103 | 105,103-105,103 | 53.32 | 115.00 |
| runtime | 2 | 212,845 | 212,845-212,845 | 36.84 | 47.29 |
| caller | 2 | 128,690 | 128,690-128,690 | 39.63 | 96.96 |
| external | 2 | 205,934 | 205,934-205,934 | 37.93 | 48.49 |
| runtime | 4 | 170,659 | 170,659-170,659 | 44.51 | 64.47 |
| caller | 4 | 161,587 | 161,587-161,587 | 44.43 | 60.23 |
| external | 4 | 185,198 | 185,198-185,198 | 42.14 | 54.06 |
| runtime | 8 | 168,847 | 168,847-168,847 | 42.84 | 56.00 |
| caller | 8 | 164,938 | 164,938-164,938 | 43.34 | 56.60 |
| external | 8 | 164,089 | 164,089-164,089 | 43.46 | 57.12 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.092 | 0.123 | 0.216 | 15.710 | 0.201 |
| caller | 1 | 0.055 | 0.003 | 0.058 | 15.820 | 0.094 |
| external | 1 | 0.047 | 0.109 | 0.156 | 15.479 | 0.189 |
| runtime | 2 | 0.067 | 0.165 | 0.233 | 8.360 | 0.197 |
| caller | 2 | 0.069 | 0.148 | 0.218 | 13.466 | 0.156 |
| external | 2 | 0.073 | 0.157 | 0.230 | 8.433 | 0.203 |
| runtime | 4 | 0.093 | 0.371 | 0.464 | 9.728 | 0.230 |
| caller | 4 | 0.097 | 0.204 | 0.301 | 10.462 | 0.214 |
| external | 4 | 0.150 | 0.298 | 0.448 | 9.903 | 0.212 |
| runtime | 8 | 0.147 | 0.473 | 0.620 | 9.349 | 0.332 |
| caller | 8 | 0.151 | 0.368 | 0.520 | 10.650 | 0.298 |
| external | 8 | 0.223 | 0.453 | 0.676 | 10.455 | 0.300 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
