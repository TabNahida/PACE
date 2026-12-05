# PACE worker/execution scaling

5 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 105,254 | 99,480-110,039 | 54.09 | 116.17 |
| caller | 1 | 107,854 | 88,731-109,701 | 53.35 | 115.71 |
| external | 1 | 105,597 | 103,857-109,754 | 53.27 | 113.61 |
| runtime | 2 | 205,671 | 130,261-207,049 | 37.77 | 49.00 |
| caller | 2 | 205,803 | 142,215-211,322 | 37.79 | 49.55 |
| external | 2 | 204,992 | 130,537-206,125 | 37.95 | 49.90 |
| runtime | 4 | 173,238 | 154,856-185,073 | 42.77 | 57.07 |
| caller | 4 | 169,475 | 163,316-184,853 | 43.27 | 57.37 |
| external | 4 | 177,657 | 174,239-180,215 | 42.50 | 58.45 |
| runtime | 8 | 163,620 | 150,350-167,045 | 43.03 | 57.96 |
| caller | 8 | 165,142 | 158,548-175,350 | 43.17 | 56.44 |
| external | 8 | 173,085 | 153,906-185,683 | 42.41 | 55.94 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.062 | 0.113 | 0.170 | 15.708 | 0.181 |
| caller | 1 | 0.054 | 0.003 | 0.057 | 15.512 | 0.089 |
| external | 1 | 0.053 | 0.123 | 0.171 | 15.560 | 0.182 |
| runtime | 2 | 0.067 | 0.160 | 0.247 | 8.485 | 0.208 |
| caller | 2 | 0.065 | 0.130 | 0.203 | 8.647 | 0.156 |
| external | 2 | 0.070 | 0.164 | 0.231 | 8.511 | 0.200 |
| runtime | 4 | 0.094 | 0.292 | 0.379 | 9.449 | 0.235 |
| caller | 4 | 0.101 | 0.194 | 0.305 | 9.788 | 0.204 |
| external | 4 | 0.091 | 0.284 | 0.376 | 9.956 | 0.230 |
| runtime | 8 | 0.154 | 0.517 | 0.671 | 10.602 | 0.312 |
| caller | 8 | 0.171 | 0.493 | 0.686 | 10.741 | 0.278 |
| external | 8 | 0.148 | 0.548 | 0.696 | 10.469 | 0.292 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
