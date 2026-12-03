# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 108,062 | 108,062-108,062 | 54.15 | 115.96 |
| caller | 1 | 108,088 | 108,088-108,088 | 53.63 | 115.34 |
| external | 1 | 106,169 | 106,169-106,169 | 55.04 | 117.50 |
| runtime | 2 | 204,797 | 204,797-204,797 | 38.25 | 47.99 |
| caller | 2 | 200,590 | 200,590-200,590 | 38.75 | 51.30 |
| external | 2 | 203,934 | 203,934-203,934 | 38.44 | 48.74 |
| runtime | 4 | 165,797 | 165,797-165,797 | 44.63 | 61.18 |
| caller | 4 | 167,776 | 167,776-167,776 | 42.37 | 62.40 |
| external | 4 | 177,707 | 177,707-177,707 | 44.42 | 55.19 |
| runtime | 8 | 162,007 | 162,007-162,007 | 47.56 | 58.16 |
| caller | 8 | 160,264 | 160,264-160,264 | 44.24 | 59.34 |
| external | 8 | 179,794 | 179,794-179,794 | 42.34 | 53.10 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.096 | 0.122 | 0.218 | 15.874 | 0.240 |
| caller | 1 | 0.059 | 0.003 | 0.061 | 15.666 | 0.089 |
| external | 1 | 0.084 | 0.103 | 0.187 | 17.534 | 0.208 |
| runtime | 2 | 0.065 | 0.195 | 0.260 | 8.772 | 0.201 |
| caller | 2 | 0.072 | 0.115 | 0.187 | 8.689 | 0.159 |
| external | 2 | 0.078 | 0.208 | 0.286 | 8.472 | 0.206 |
| runtime | 4 | 0.109 | 0.302 | 0.412 | 10.887 | 0.234 |
| caller | 4 | 0.124 | 0.175 | 0.299 | 9.954 | 0.203 |
| external | 4 | 0.096 | 0.326 | 0.423 | 9.716 | 0.254 |
| runtime | 8 | 0.150 | 0.483 | 0.633 | 10.649 | 0.319 |
| caller | 8 | 0.154 | 0.442 | 0.597 | 11.056 | 0.296 |
| external | 8 | 0.210 | 0.530 | 0.740 | 10.179 | 0.300 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
