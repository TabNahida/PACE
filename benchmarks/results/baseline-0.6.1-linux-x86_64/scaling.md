# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 105,053 | 93,002-106,542 | 54.52 | 120.32 |
| caller | 1 | 98,170 | 81,973-111,817 | 55.20 | 140.50 |
| external | 1 | 106,703 | 102,852-108,477 | 53.98 | 118.34 |
| runtime | 2 | 198,706 | 129,089-204,107 | 38.84 | 60.34 |
| caller | 2 | 208,143 | 138,843-209,677 | 37.46 | 49.23 |
| external | 2 | 205,181 | 151,985-206,351 | 37.86 | 51.30 |
| runtime | 4 | 172,972 | 167,066-181,017 | 42.56 | 58.54 |
| caller | 4 | 170,242 | 145,324-182,140 | 43.43 | 57.00 |
| external | 4 | 166,465 | 161,239-181,115 | 43.89 | 58.68 |
| runtime | 8 | 163,826 | 158,053-172,633 | 43.26 | 56.73 |
| caller | 8 | 167,933 | 166,934-175,688 | 42.72 | 56.21 |
| external | 8 | 165,252 | 156,004-182,755 | 42.90 | 56.29 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.049 | 0.120 | 0.169 | 16.120 | 0.182 |
| caller | 1 | 0.054 | 0.003 | 0.057 | 15.541 | 0.094 |
| external | 1 | 0.047 | 0.125 | 0.171 | 15.712 | 0.170 |
| runtime | 2 | 0.070 | 0.165 | 0.241 | 8.828 | 0.205 |
| caller | 2 | 0.065 | 0.115 | 0.178 | 8.534 | 0.162 |
| external | 2 | 0.071 | 0.160 | 0.232 | 8.554 | 0.200 |
| runtime | 4 | 0.090 | 0.298 | 0.388 | 9.745 | 0.224 |
| caller | 4 | 0.105 | 0.206 | 0.302 | 10.176 | 0.210 |
| external | 4 | 0.090 | 0.281 | 0.374 | 10.249 | 0.229 |
| runtime | 8 | 0.160 | 0.484 | 0.644 | 10.622 | 0.274 |
| caller | 8 | 0.176 | 0.410 | 0.586 | 10.491 | 0.299 |
| external | 8 | 0.185 | 0.538 | 0.709 | 10.220 | 0.292 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
