# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 100,577 | 100,577-100,577 | 78.17 | 95.74 |
| caller | 1 | 96,776 | 96,776-96,776 | 81.28 | 100.50 |
| external | 1 | 94,929 | 94,929-94,929 | 83.28 | 99.32 |
| runtime | 2 | 167,801 | 167,801-167,801 | 45.78 | 59.80 |
| caller | 2 | 166,909 | 166,909-166,909 | 46.76 | 57.78 |
| external | 2 | 161,020 | 161,020-161,020 | 48.48 | 59.21 |
| runtime | 4 | 188,250 | 188,250-188,250 | 37.14 | 57.65 |
| caller | 4 | 188,471 | 188,471-188,471 | 37.39 | 54.32 |
| external | 4 | 172,629 | 172,629-172,629 | 43.71 | 56.48 |
| runtime | 8 | 155,980 | 155,980-155,980 | 47.99 | 59.20 |
| caller | 8 | 173,024 | 173,024-173,024 | 44.01 | 56.43 |
| external | 8 | 153,255 | 153,255-153,255 | 44.11 | 60.51 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.098 | 0.130 | 0.228 | 17.191 | 0.164 |
| caller | 1 | 0.122 | 0.003 | 0.124 | 17.675 | 0.102 |
| external | 1 | 0.092 | 0.130 | 0.222 | 17.882 | 0.225 |
| runtime | 2 | 0.166 | 0.197 | 0.363 | 10.270 | 0.218 |
| caller | 2 | 0.157 | 0.120 | 0.277 | 10.368 | 0.183 |
| external | 2 | 0.147 | 0.163 | 0.309 | 10.763 | 0.205 |
| runtime | 4 | 0.300 | 0.353 | 0.653 | 10.874 | 0.210 |
| caller | 4 | 0.183 | 0.229 | 0.412 | 8.676 | 0.245 |
| external | 4 | 0.186 | 0.315 | 0.501 | 10.665 | 0.226 |
| runtime | 8 | 0.335 | 0.486 | 0.821 | 10.785 | 0.323 |
| caller | 8 | 0.414 | 0.447 | 0.861 | 10.670 | 0.291 |
| external | 8 | 0.367 | 0.449 | 0.816 | 9.743 | 0.309 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
