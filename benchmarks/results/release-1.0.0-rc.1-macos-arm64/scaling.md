# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 236,009 | 222,178-239,377 | 30.88 | 79.50 |
| caller | 1 | 237,321 | 234,760-238,533 | 30.71 | 81.79 |
| external | 1 | 236,804 | 234,317-238,969 | 30.67 | 79.50 |
| runtime | 2 | 272,436 | 261,064-276,811 | 27.79 | 54.46 |
| caller | 2 | 272,384 | 267,984-274,342 | 27.75 | 54.67 |
| external | 2 | 271,420 | 267,504-272,420 | 27.71 | 55.33 |
| runtime | 4 | 243,499 | 242,327-244,535 | 31.29 | 57.54 |
| caller | 4 | 243,344 | 242,442-244,623 | 31.33 | 57.83 |
| external | 4 | 244,784 | 243,620-245,268 | 31.08 | 57.29 |
| runtime | 8 | 218,490 | 183,711-219,654 | 35.25 | 60.50 |
| caller | 8 | 219,733 | 217,773-221,095 | 35.04 | 59.71 |
| external | 8 | 219,222 | 218,257-221,344 | 35.08 | 60.58 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.015 | 0.010 | 0.023 | 7.199 | 0.082 |
| caller | 1 | 0.013 | 0.002 | 0.015 | 7.185 | 0.076 |
| external | 1 | 0.013 | 0.010 | 0.023 | 7.207 | 0.081 |
| runtime | 2 | 0.019 | 0.013 | 0.032 | 6.237 | 0.085 |
| caller | 2 | 0.019 | 0.013 | 0.031 | 6.296 | 0.088 |
| external | 2 | 0.019 | 0.012 | 0.031 | 6.243 | 0.084 |
| runtime | 4 | 0.027 | 0.020 | 0.047 | 6.902 | 0.119 |
| caller | 4 | 0.029 | 0.017 | 0.046 | 6.948 | 0.117 |
| external | 4 | 0.029 | 0.020 | 0.048 | 6.828 | 0.117 |
| runtime | 8 | 0.049 | 0.036 | 0.086 | 7.490 | 0.142 |
| caller | 8 | 0.049 | 0.036 | 0.087 | 7.401 | 0.132 |
| external | 8 | 0.050 | 0.035 | 0.085 | 7.608 | 0.131 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
