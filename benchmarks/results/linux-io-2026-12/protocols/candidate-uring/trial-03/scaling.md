# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 114,545 | 114,545-114,545 | 68.61 | 84.89 |
| caller | 1 | 113,143 | 113,143-113,143 | 67.44 | 125.72 |
| external | 1 | 114,288 | 114,288-114,288 | 68.74 | 86.08 |
| runtime | 2 | 187,814 | 187,814-187,814 | 41.48 | 52.19 |
| caller | 2 | 164,595 | 164,595-164,595 | 43.01 | 68.97 |
| external | 2 | 183,488 | 183,488-183,488 | 42.41 | 52.81 |
| runtime | 4 | 160,546 | 160,546-160,546 | 47.06 | 60.13 |
| caller | 4 | 180,850 | 180,850-180,850 | 44.93 | 55.27 |
| external | 4 | 177,735 | 177,735-177,735 | 44.15 | 59.01 |
| runtime | 8 | 153,104 | 153,104-153,104 | 45.85 | 60.73 |
| caller | 8 | 159,213 | 159,213-159,213 | 44.83 | 57.66 |
| external | 8 | 153,305 | 153,305-153,305 | 45.51 | 62.03 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.143 | 0.148 | 0.291 | 15.284 | 0.170 |
| caller | 1 | 0.162 | 0.024 | 0.185 | 14.651 | 0.102 |
| external | 1 | 0.138 | 0.151 | 0.289 | 14.963 | 0.191 |
| runtime | 2 | 0.154 | 0.167 | 0.320 | 9.311 | 0.214 |
| caller | 2 | 0.178 | 0.152 | 0.329 | 9.564 | 0.216 |
| external | 2 | 0.174 | 0.166 | 0.340 | 9.997 | 0.211 |
| runtime | 4 | 0.286 | 0.290 | 0.576 | 10.214 | 0.234 |
| caller | 4 | 0.274 | 0.265 | 0.539 | 10.060 | 0.207 |
| external | 4 | 0.274 | 0.296 | 0.570 | 9.971 | 0.297 |
| runtime | 8 | 0.429 | 0.618 | 1.047 | 11.098 | 0.322 |
| caller | 8 | 0.480 | 0.528 | 1.008 | 10.891 | 0.315 |
| external | 8 | 0.461 | 0.537 | 0.998 | 10.502 | 0.315 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
