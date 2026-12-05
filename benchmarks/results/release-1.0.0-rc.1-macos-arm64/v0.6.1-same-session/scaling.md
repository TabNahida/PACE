# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 235,090 | 217,498-240,506 | 30.92 | 81.12 |
| caller | 1 | 235,959 | 232,499-236,927 | 30.83 | 82.71 |
| external | 1 | 237,149 | 234,708-238,263 | 30.83 | 80.46 |
| runtime | 2 | 272,444 | 270,806-273,917 | 27.71 | 54.25 |
| caller | 2 | 271,350 | 268,883-276,560 | 27.92 | 54.08 |
| external | 2 | 272,194 | 270,891-273,041 | 27.71 | 54.42 |
| runtime | 4 | 243,409 | 242,161-245,072 | 31.25 | 58.12 |
| caller | 4 | 245,803 | 243,480-248,578 | 30.96 | 57.54 |
| external | 4 | 243,245 | 227,960-248,179 | 31.33 | 57.67 |
| runtime | 8 | 218,691 | 218,319-218,785 | 35.17 | 60.46 |
| caller | 8 | 220,779 | 219,228-221,754 | 34.96 | 60.00 |
| external | 8 | 218,038 | 216,903-223,781 | 35.29 | 59.75 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.012 | 0.011 | 0.022 | 7.324 | 0.078 |
| caller | 1 | 0.012 | 0.002 | 0.014 | 7.095 | 0.094 |
| external | 1 | 0.012 | 0.010 | 0.021 | 7.225 | 0.086 |
| runtime | 2 | 0.019 | 0.012 | 0.031 | 6.233 | 0.088 |
| caller | 2 | 0.018 | 0.009 | 0.027 | 6.186 | 0.076 |
| external | 2 | 0.018 | 0.012 | 0.030 | 6.209 | 0.089 |
| runtime | 4 | 0.026 | 0.020 | 0.046 | 6.819 | 0.119 |
| caller | 4 | 0.027 | 0.018 | 0.045 | 6.752 | 0.111 |
| external | 4 | 0.026 | 0.019 | 0.045 | 6.896 | 0.127 |
| runtime | 8 | 0.046 | 0.035 | 0.080 | 7.462 | 0.133 |
| caller | 8 | 0.046 | 0.032 | 0.080 | 7.516 | 0.127 |
| external | 8 | 0.046 | 0.034 | 0.079 | 7.687 | 0.134 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
