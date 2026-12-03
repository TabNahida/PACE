# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 107,339 | 107,339-107,339 | 54.47 | 118.35 |
| caller | 1 | 87,275 | 87,275-87,275 | 65.54 | 146.23 |
| external | 1 | 103,254 | 103,254-103,254 | 55.56 | 120.91 |
| runtime | 2 | 158,445 | 158,445-158,445 | 38.97 | 97.09 |
| caller | 2 | 206,682 | 206,682-206,682 | 37.87 | 47.51 |
| external | 2 | 198,902 | 198,902-198,902 | 38.90 | 53.14 |
| runtime | 4 | 180,945 | 180,945-180,945 | 42.82 | 54.49 |
| caller | 4 | 162,706 | 162,706-162,706 | 44.08 | 57.66 |
| external | 4 | 172,837 | 172,837-172,837 | 42.90 | 57.29 |
| runtime | 8 | 167,416 | 167,416-167,416 | 42.99 | 56.55 |
| caller | 8 | 163,060 | 163,060-163,060 | 44.03 | 57.13 |
| external | 8 | 165,232 | 165,232-165,232 | 43.14 | 59.87 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.102 | 0.162 | 0.264 | 15.964 | 0.225 |
| caller | 1 | 0.054 | 0.006 | 0.060 | 20.462 | 0.089 |
| external | 1 | 0.051 | 0.118 | 0.169 | 16.371 | 0.200 |
| runtime | 2 | 0.065 | 0.187 | 0.252 | 13.892 | 0.204 |
| caller | 2 | 0.085 | 0.123 | 0.207 | 8.435 | 0.159 |
| external | 2 | 0.074 | 0.250 | 0.325 | 8.863 | 0.204 |
| runtime | 4 | 0.099 | 0.256 | 0.355 | 9.604 | 0.234 |
| caller | 4 | 0.102 | 0.242 | 0.343 | 10.070 | 0.212 |
| external | 4 | 0.126 | 0.275 | 0.401 | 9.400 | 0.225 |
| runtime | 8 | 0.148 | 0.575 | 0.723 | 11.370 | 0.294 |
| caller | 8 | 0.183 | 0.380 | 0.564 | 10.395 | 0.277 |
| external | 8 | 0.143 | 0.487 | 0.630 | 10.444 | 0.271 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
