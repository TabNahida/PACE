# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 113,029 | 113,029-113,029 | 69.69 | 82.89 |
| caller | 1 | 116,454 | 116,454-116,454 | 67.61 | 82.46 |
| external | 1 | 117,960 | 117,960-117,960 | 66.82 | 80.28 |
| runtime | 2 | 189,698 | 189,698-189,698 | 41.04 | 51.90 |
| caller | 2 | 170,041 | 170,041-170,041 | 42.95 | 57.20 |
| external | 2 | 178,572 | 178,572-178,572 | 41.35 | 59.66 |
| runtime | 4 | 150,101 | 150,101-150,101 | 47.21 | 62.70 |
| caller | 4 | 178,518 | 178,518-178,518 | 45.37 | 54.88 |
| external | 4 | 177,369 | 177,369-177,369 | 35.65 | 55.48 |
| runtime | 8 | 156,829 | 156,829-156,829 | 46.10 | 60.55 |
| caller | 8 | 155,058 | 155,058-155,058 | 45.05 | 59.00 |
| external | 8 | 154,602 | 154,602-154,602 | 46.26 | 60.80 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.199 | 0.166 | 0.364 | 15.031 | 0.230 |
| caller | 1 | 0.115 | 0.006 | 0.120 | 14.782 | 0.109 |
| external | 1 | 0.137 | 0.197 | 0.334 | 14.715 | 0.183 |
| runtime | 2 | 0.145 | 0.152 | 0.297 | 9.141 | 0.210 |
| caller | 2 | 0.158 | 0.121 | 0.279 | 10.182 | 0.179 |
| external | 2 | 0.213 | 0.199 | 0.411 | 11.682 | 0.203 |
| runtime | 4 | 0.301 | 0.300 | 0.601 | 10.906 | 0.253 |
| caller | 4 | 0.219 | 0.236 | 0.456 | 9.941 | 0.263 |
| external | 4 | 0.223 | 0.249 | 0.471 | 9.920 | 0.253 |
| runtime | 8 | 0.476 | 0.403 | 0.879 | 11.317 | 0.294 |
| caller | 8 | 0.408 | 0.487 | 0.895 | 10.983 | 0.333 |
| external | 8 | 0.364 | 0.539 | 0.904 | 10.635 | 0.300 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
