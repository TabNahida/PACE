# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 89,624 | 89,624-89,624 | 87.56 | 112.49 |
| caller | 1 | 112,673 | 112,673-112,673 | 69.71 | 88.22 |
| external | 1 | 116,865 | 116,865-116,865 | 67.43 | 80.83 |
| runtime | 2 | 183,897 | 183,897-183,897 | 41.27 | 54.75 |
| caller | 2 | 169,111 | 169,111-169,111 | 41.73 | 62.93 |
| external | 2 | 187,276 | 187,276-187,276 | 41.65 | 59.19 |
| runtime | 4 | 171,881 | 171,881-171,881 | 45.54 | 64.82 |
| caller | 4 | 176,306 | 176,306-176,306 | 45.23 | 60.81 |
| external | 4 | 173,549 | 173,549-173,549 | 45.30 | 57.23 |
| runtime | 8 | 163,626 | 163,626-163,626 | 45.70 | 59.25 |
| caller | 8 | 152,584 | 152,584-152,584 | 48.65 | 61.65 |
| external | 8 | 150,012 | 150,012-150,012 | 44.65 | 64.41 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.183 | 0.164 | 0.347 | 19.251 | 0.308 |
| caller | 1 | 0.144 | 0.006 | 0.150 | 15.145 | 0.104 |
| external | 1 | 0.105 | 0.125 | 0.230 | 14.871 | 0.201 |
| runtime | 2 | 0.224 | 0.158 | 0.382 | 9.390 | 0.249 |
| caller | 2 | 0.147 | 0.148 | 0.295 | 11.853 | 0.180 |
| external | 2 | 0.239 | 0.159 | 0.397 | 9.388 | 0.226 |
| runtime | 4 | 0.275 | 0.296 | 0.572 | 9.658 | 0.329 |
| caller | 4 | 0.332 | 0.224 | 0.555 | 11.043 | 0.235 |
| external | 4 | 0.247 | 0.333 | 0.581 | 9.695 | 0.252 |
| runtime | 8 | 0.365 | 0.474 | 0.840 | 11.078 | 0.310 |
| caller | 8 | 0.362 | 0.423 | 0.785 | 11.726 | 0.327 |
| external | 8 | 0.440 | 0.542 | 0.982 | 11.201 | 0.325 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
