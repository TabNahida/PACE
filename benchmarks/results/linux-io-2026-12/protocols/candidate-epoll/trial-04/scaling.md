# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 101,375 | 101,375-101,375 | 56.86 | 121.38 |
| caller | 1 | 94,657 | 94,657-94,657 | 63.68 | 143.74 |
| external | 1 | 99,190 | 99,190-99,190 | 56.49 | 121.24 |
| runtime | 2 | 134,108 | 134,108-134,108 | 40.94 | 101.24 |
| caller | 2 | 120,276 | 120,276-120,276 | 40.10 | 104.66 |
| external | 2 | 141,978 | 141,978-141,978 | 38.41 | 73.32 |
| runtime | 4 | 165,284 | 165,284-165,284 | 44.37 | 61.23 |
| caller | 4 | 174,883 | 174,883-174,883 | 42.66 | 55.15 |
| external | 4 | 178,328 | 178,328-178,328 | 43.20 | 59.70 |
| runtime | 8 | 163,285 | 163,285-163,285 | 43.06 | 56.72 |
| caller | 8 | 159,993 | 159,993-159,993 | 43.79 | 60.69 |
| external | 8 | 156,127 | 156,127-156,127 | 42.82 | 62.73 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.128 | 0.131 | 0.258 | 16.741 | 0.193 |
| caller | 1 | 0.059 | 0.003 | 0.062 | 22.261 | 0.096 |
| external | 1 | 0.053 | 0.120 | 0.173 | 16.448 | 0.210 |
| runtime | 2 | 0.082 | 0.176 | 0.257 | 13.757 | 0.205 |
| caller | 2 | 0.074 | 0.120 | 0.195 | 14.126 | 0.167 |
| external | 2 | 0.079 | 0.183 | 0.262 | 11.835 | 0.223 |
| runtime | 4 | 0.101 | 0.309 | 0.410 | 10.334 | 0.262 |
| caller | 4 | 0.136 | 0.277 | 0.413 | 10.312 | 0.213 |
| external | 4 | 0.106 | 0.347 | 0.454 | 10.364 | 0.232 |
| runtime | 8 | 0.146 | 0.524 | 0.670 | 10.539 | 0.320 |
| caller | 8 | 0.220 | 0.437 | 0.657 | 10.686 | 0.300 |
| external | 8 | 0.184 | 0.589 | 0.773 | 11.583 | 0.303 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
