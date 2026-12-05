# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 108,912 | 105,058-110,792 | 53.54 | 116.00 |
| caller | 1 | 101,312 | 79,672-110,085 | 54.87 | 120.44 |
| external | 1 | 105,945 | 102,177-109,298 | 53.78 | 114.61 |
| runtime | 2 | 206,946 | 132,061-209,828 | 37.67 | 49.68 |
| caller | 2 | 205,416 | 137,701-206,906 | 38.05 | 50.47 |
| external | 2 | 193,806 | 137,339-211,388 | 37.46 | 72.14 |
| runtime | 4 | 173,251 | 152,500-183,245 | 42.24 | 56.97 |
| caller | 4 | 173,876 | 160,434-187,494 | 42.33 | 56.78 |
| external | 4 | 177,999 | 162,834-179,523 | 43.08 | 55.56 |
| runtime | 8 | 158,758 | 158,300-166,158 | 43.10 | 58.94 |
| caller | 8 | 164,098 | 155,727-184,069 | 43.84 | 57.35 |
| external | 8 | 162,231 | 159,715-183,780 | 42.43 | 57.15 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.073 | 0.111 | 0.179 | 15.813 | 0.185 |
| caller | 1 | 0.053 | 0.003 | 0.055 | 15.885 | 0.094 |
| external | 1 | 0.059 | 0.128 | 0.187 | 15.472 | 0.172 |
| runtime | 2 | 0.076 | 0.176 | 0.245 | 8.400 | 0.201 |
| caller | 2 | 0.087 | 0.124 | 0.201 | 8.547 | 0.173 |
| external | 2 | 0.101 | 0.190 | 0.292 | 11.645 | 0.200 |
| runtime | 4 | 0.109 | 0.279 | 0.388 | 9.901 | 0.230 |
| caller | 4 | 0.097 | 0.230 | 0.327 | 9.803 | 0.218 |
| external | 4 | 0.130 | 0.244 | 0.377 | 10.362 | 0.229 |
| runtime | 8 | 0.143 | 0.551 | 0.694 | 10.847 | 0.289 |
| caller | 8 | 0.183 | 0.430 | 0.648 | 10.556 | 0.290 |
| external | 8 | 0.181 | 0.576 | 0.730 | 10.350 | 0.295 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
