# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 104,495 | 104,495-104,495 | 55.24 | 128.22 |
| caller | 1 | 78,577 | 78,577-78,577 | 72.35 | 156.71 |
| external | 1 | 83,243 | 83,243-83,243 | 66.73 | 145.08 |
| runtime | 2 | 206,458 | 206,458-206,458 | 37.67 | 52.03 |
| caller | 2 | 205,569 | 205,569-205,569 | 38.02 | 49.44 |
| external | 2 | 196,815 | 196,815-196,815 | 38.65 | 52.33 |
| runtime | 4 | 164,993 | 164,993-164,993 | 44.60 | 62.73 |
| caller | 4 | 170,936 | 170,936-170,936 | 42.89 | 57.45 |
| external | 4 | 174,334 | 174,334-174,334 | 43.61 | 63.71 |
| runtime | 8 | 152,449 | 152,449-152,449 | 48.53 | 64.02 |
| caller | 8 | 159,067 | 159,067-159,067 | 47.51 | 62.48 |
| external | 8 | 161,011 | 161,011-161,011 | 42.56 | 57.45 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.091 | 0.166 | 0.257 | 16.289 | 0.247 |
| caller | 1 | 0.051 | 0.006 | 0.057 | 21.198 | 0.097 |
| external | 1 | 0.056 | 0.158 | 0.213 | 15.890 | 0.180 |
| runtime | 2 | 0.077 | 0.170 | 0.247 | 8.348 | 0.219 |
| caller | 2 | 0.063 | 0.117 | 0.180 | 8.506 | 0.165 |
| external | 2 | 0.069 | 0.159 | 0.227 | 8.768 | 0.194 |
| runtime | 4 | 0.094 | 0.330 | 0.424 | 10.302 | 0.226 |
| caller | 4 | 0.100 | 0.262 | 0.362 | 9.338 | 0.226 |
| external | 4 | 0.105 | 0.262 | 0.367 | 9.944 | 0.245 |
| runtime | 8 | 0.174 | 0.557 | 0.731 | 11.496 | 0.369 |
| caller | 8 | 0.222 | 0.561 | 0.783 | 11.761 | 0.322 |
| external | 8 | 0.165 | 0.616 | 0.782 | 10.250 | 0.284 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
