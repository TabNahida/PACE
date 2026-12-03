# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 117,073 | 117,073-117,073 | 67.24 | 82.54 |
| caller | 1 | 116,602 | 116,602-116,602 | 67.43 | 82.54 |
| external | 1 | 117,797 | 117,797-117,797 | 66.95 | 79.11 |
| runtime | 2 | 182,202 | 182,202-182,202 | 41.42 | 64.74 |
| caller | 2 | 146,714 | 146,714-146,714 | 42.39 | 69.44 |
| external | 2 | 177,589 | 177,589-177,589 | 42.81 | 56.62 |
| runtime | 4 | 159,728 | 159,728-159,728 | 45.51 | 61.34 |
| caller | 4 | 168,501 | 168,501-168,501 | 46.24 | 60.94 |
| external | 4 | 187,235 | 187,235-187,235 | 35.88 | 57.10 |
| runtime | 8 | 155,688 | 155,688-155,688 | 45.03 | 59.61 |
| caller | 8 | 157,204 | 157,204-157,204 | 46.11 | 61.54 |
| external | 8 | 146,691 | 146,691-146,691 | 46.03 | 68.45 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.116 | 0.129 | 0.245 | 14.972 | 0.171 |
| caller | 1 | 0.135 | 0.021 | 0.156 | 14.874 | 0.105 |
| external | 1 | 0.111 | 0.192 | 0.303 | 14.517 | 0.193 |
| runtime | 2 | 0.143 | 0.175 | 0.317 | 12.594 | 0.214 |
| caller | 2 | 0.201 | 0.160 | 0.361 | 11.936 | 0.177 |
| external | 2 | 0.198 | 0.178 | 0.376 | 9.733 | 0.208 |
| runtime | 4 | 0.250 | 0.311 | 0.561 | 9.848 | 0.253 |
| caller | 4 | 0.282 | 0.179 | 0.461 | 10.294 | 0.224 |
| external | 4 | 0.218 | 0.277 | 0.496 | 9.470 | 0.259 |
| runtime | 8 | 0.419 | 0.572 | 0.991 | 10.702 | 0.289 |
| caller | 8 | 0.354 | 0.516 | 0.870 | 10.807 | 0.291 |
| external | 8 | 0.467 | 0.497 | 0.964 | 10.843 | 0.339 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
