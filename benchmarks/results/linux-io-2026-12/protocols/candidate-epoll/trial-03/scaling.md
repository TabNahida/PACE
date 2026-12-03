# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 84,605 | 84,605-84,605 | 65.72 | 142.72 |
| caller | 1 | 103,317 | 103,317-103,317 | 54.12 | 113.69 |
| external | 1 | 107,036 | 107,036-107,036 | 54.13 | 115.12 |
| runtime | 2 | 147,976 | 147,976-147,976 | 37.79 | 73.41 |
| caller | 2 | 139,337 | 139,337-139,337 | 39.32 | 98.96 |
| external | 2 | 123,019 | 123,019-123,019 | 39.84 | 102.94 |
| runtime | 4 | 176,472 | 176,472-176,472 | 42.30 | 54.17 |
| caller | 4 | 174,509 | 174,509-174,509 | 42.67 | 57.56 |
| external | 4 | 162,743 | 162,743-162,743 | 43.90 | 63.18 |
| runtime | 8 | 158,558 | 158,558-158,558 | 42.62 | 57.45 |
| caller | 8 | 162,657 | 162,657-162,657 | 43.30 | 60.36 |
| external | 8 | 163,642 | 163,642-163,642 | 43.04 | 56.17 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.100 | 0.175 | 0.276 | 20.475 | 0.211 |
| caller | 1 | 0.069 | 0.003 | 0.071 | 15.614 | 0.085 |
| external | 1 | 0.051 | 0.144 | 0.195 | 15.752 | 0.183 |
| runtime | 2 | 0.079 | 0.167 | 0.246 | 12.564 | 0.223 |
| caller | 2 | 0.073 | 0.129 | 0.201 | 11.761 | 0.170 |
| external | 2 | 0.079 | 0.132 | 0.211 | 13.674 | 0.235 |
| runtime | 4 | 0.141 | 0.314 | 0.455 | 10.096 | 0.271 |
| caller | 4 | 0.149 | 0.185 | 0.334 | 9.395 | 0.208 |
| external | 4 | 0.106 | 0.308 | 0.414 | 10.298 | 0.232 |
| runtime | 8 | 0.206 | 0.604 | 0.810 | 10.417 | 0.324 |
| caller | 8 | 0.147 | 0.404 | 0.552 | 10.574 | 0.282 |
| external | 8 | 0.177 | 0.486 | 0.663 | 10.511 | 0.338 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
