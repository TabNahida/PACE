# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 116,821 | 116,821-116,821 | 67.50 | 79.32 |
| caller | 1 | 93,373 | 93,373-93,373 | 86.85 | 111.31 |
| external | 1 | 117,929 | 117,929-117,929 | 66.63 | 83.31 |
| runtime | 2 | 186,326 | 186,326-186,326 | 41.63 | 54.18 |
| caller | 2 | 184,031 | 184,031-184,031 | 41.46 | 56.59 |
| external | 2 | 189,109 | 189,109-189,109 | 41.29 | 52.69 |
| runtime | 4 | 182,134 | 182,134-182,134 | 38.42 | 58.60 |
| caller | 4 | 174,071 | 174,071-174,071 | 44.63 | 58.65 |
| external | 4 | 183,216 | 183,216-183,216 | 42.81 | 56.59 |
| runtime | 8 | 168,661 | 168,661-168,661 | 44.95 | 58.61 |
| caller | 8 | 160,738 | 160,738-160,738 | 44.69 | 60.17 |
| external | 8 | 173,532 | 173,532-173,532 | 44.72 | 55.24 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.121 | 0.126 | 0.247 | 14.856 | 0.186 |
| caller | 1 | 0.114 | 0.006 | 0.121 | 18.354 | 0.095 |
| external | 1 | 0.109 | 0.142 | 0.252 | 14.514 | 0.184 |
| runtime | 2 | 0.186 | 0.175 | 0.361 | 9.372 | 0.223 |
| caller | 2 | 0.143 | 0.123 | 0.266 | 11.605 | 0.171 |
| external | 2 | 0.190 | 0.191 | 0.381 | 9.129 | 0.214 |
| runtime | 4 | 0.263 | 0.242 | 0.505 | 9.908 | 0.241 |
| caller | 4 | 0.253 | 0.205 | 0.458 | 10.069 | 0.211 |
| external | 4 | 0.228 | 0.249 | 0.477 | 9.989 | 0.265 |
| runtime | 8 | 0.380 | 0.449 | 0.829 | 10.847 | 0.286 |
| caller | 8 | 0.447 | 0.460 | 0.907 | 10.644 | 0.279 |
| external | 8 | 0.403 | 0.524 | 0.927 | 10.055 | 0.337 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
