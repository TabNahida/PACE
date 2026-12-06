# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 257,429 | 234,635-259,434 | 28.33 | 73.42 |
| caller | 1 | 256,375 | 255,408-260,746 | 28.38 | 73.25 |
| external | 1 | 257,066 | 255,667-258,876 | 28.33 | 72.50 |
| runtime | 2 | 292,171 | 290,081-293,407 | 25.88 | 49.62 |
| caller | 2 | 291,273 | 288,736-292,715 | 25.96 | 51.00 |
| external | 2 | 290,703 | 290,343-292,806 | 25.96 | 50.29 |
| runtime | 4 | 275,093 | 272,985-275,293 | 27.79 | 49.71 |
| caller | 4 | 273,691 | 272,673-276,092 | 27.96 | 49.33 |
| external | 4 | 274,358 | 273,245-275,116 | 27.79 | 49.75 |
| runtime | 8 | 254,284 | 251,743-255,215 | 30.17 | 52.00 |
| caller | 8 | 254,779 | 253,133-256,985 | 30.04 | 51.67 |
| external | 8 | 254,896 | 251,163-256,748 | 30.04 | 51.67 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.013 | 0.011 | 0.024 | 6.607 | 0.095 |
| caller | 1 | 0.014 | 0.003 | 0.017 | 6.621 | 0.073 |
| external | 1 | 0.014 | 0.011 | 0.025 | 6.770 | 0.079 |
| runtime | 2 | 0.021 | 0.013 | 0.034 | 5.915 | 0.088 |
| caller | 2 | 0.022 | 0.013 | 0.033 | 5.940 | 0.081 |
| external | 2 | 0.021 | 0.013 | 0.034 | 5.900 | 0.088 |
| runtime | 4 | 0.030 | 0.022 | 0.052 | 6.206 | 0.121 |
| caller | 4 | 0.030 | 0.018 | 0.049 | 6.165 | 0.109 |
| external | 4 | 0.030 | 0.020 | 0.051 | 6.184 | 0.121 |
| runtime | 8 | 0.054 | 0.037 | 0.091 | 6.503 | 0.137 |
| caller | 8 | 0.056 | 0.033 | 0.088 | 6.567 | 0.130 |
| external | 8 | 0.051 | 0.036 | 0.090 | 6.533 | 0.126 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
