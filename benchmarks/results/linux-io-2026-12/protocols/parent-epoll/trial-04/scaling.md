# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 107,967 | 107,967-107,967 | 52.81 | 114.93 |
| caller | 1 | 102,305 | 102,305-102,305 | 54.66 | 130.16 |
| external | 1 | 110,465 | 110,465-110,465 | 52.92 | 114.60 |
| runtime | 2 | 204,403 | 204,403-204,403 | 38.35 | 50.30 |
| caller | 2 | 201,676 | 201,676-201,676 | 38.35 | 49.38 |
| external | 2 | 159,919 | 159,919-159,919 | 38.05 | 74.62 |
| runtime | 4 | 179,098 | 179,098-179,098 | 42.34 | 55.75 |
| caller | 4 | 163,851 | 163,851-163,851 | 42.59 | 61.03 |
| external | 4 | 184,065 | 184,065-184,065 | 42.12 | 52.40 |
| runtime | 8 | 174,253 | 174,253-174,253 | 42.51 | 55.16 |
| caller | 8 | 160,342 | 160,342-160,342 | 42.63 | 58.04 |
| external | 8 | 162,548 | 162,548-162,548 | 44.75 | 59.76 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.059 | 0.119 | 0.179 | 15.994 | 0.225 |
| caller | 1 | 0.058 | 0.003 | 0.061 | 16.065 | 0.094 |
| external | 1 | 0.055 | 0.145 | 0.200 | 15.414 | 0.184 |
| runtime | 2 | 0.076 | 0.155 | 0.231 | 8.574 | 0.211 |
| caller | 2 | 0.070 | 0.157 | 0.227 | 8.658 | 0.158 |
| external | 2 | 0.070 | 0.169 | 0.240 | 11.929 | 0.205 |
| runtime | 4 | 0.108 | 0.363 | 0.471 | 9.612 | 0.237 |
| caller | 4 | 0.096 | 0.234 | 0.330 | 10.608 | 0.255 |
| external | 4 | 0.163 | 0.273 | 0.436 | 9.619 | 0.217 |
| runtime | 8 | 0.156 | 0.455 | 0.611 | 10.182 | 0.287 |
| caller | 8 | 0.150 | 0.438 | 0.588 | 10.400 | 0.264 |
| external | 8 | 0.224 | 0.476 | 0.700 | 10.533 | 0.277 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
