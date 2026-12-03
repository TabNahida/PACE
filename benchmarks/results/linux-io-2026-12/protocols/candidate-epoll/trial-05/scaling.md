# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 108,353 | 108,353-108,353 | 53.75 | 117.55 |
| caller | 1 | 97,704 | 97,704-97,704 | 61.06 | 138.67 |
| external | 1 | 106,091 | 106,091-106,091 | 55.06 | 118.62 |
| runtime | 2 | 200,138 | 200,138-200,138 | 39.06 | 47.46 |
| caller | 2 | 199,310 | 199,310-199,310 | 39.16 | 50.41 |
| external | 2 | 203,740 | 203,740-203,740 | 38.23 | 48.45 |
| runtime | 4 | 167,007 | 167,007-167,007 | 43.13 | 57.15 |
| caller | 4 | 172,998 | 172,998-172,998 | 42.60 | 63.28 |
| external | 4 | 171,601 | 171,601-171,601 | 41.20 | 56.42 |
| runtime | 8 | 166,657 | 166,657-166,657 | 43.52 | 56.50 |
| caller | 8 | 160,204 | 160,204-160,204 | 42.74 | 64.32 |
| external | 8 | 162,274 | 162,274-162,274 | 44.91 | 57.83 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.118 | 0.176 | 0.294 | 16.041 | 0.189 |
| caller | 1 | 0.052 | 0.005 | 0.058 | 19.389 | 0.092 |
| external | 1 | 0.060 | 0.134 | 0.194 | 16.041 | 0.197 |
| runtime | 2 | 0.108 | 0.180 | 0.288 | 8.730 | 0.222 |
| caller | 2 | 0.081 | 0.098 | 0.179 | 8.800 | 0.169 |
| external | 2 | 0.074 | 0.183 | 0.257 | 8.506 | 0.211 |
| runtime | 4 | 0.128 | 0.330 | 0.457 | 9.264 | 0.235 |
| caller | 4 | 0.101 | 0.287 | 0.388 | 10.639 | 0.212 |
| external | 4 | 0.133 | 0.294 | 0.427 | 9.476 | 0.244 |
| runtime | 8 | 0.169 | 0.526 | 0.696 | 10.666 | 0.286 |
| caller | 8 | 0.147 | 0.544 | 0.691 | 10.454 | 0.275 |
| external | 8 | 0.148 | 0.677 | 0.826 | 11.195 | 0.275 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
