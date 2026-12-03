# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 107,929 | 107,929-107,929 | 54.15 | 115.05 |
| caller | 1 | 106,971 | 106,971-106,971 | 54.71 | 117.24 |
| external | 1 | 109,656 | 109,656-109,656 | 53.30 | 113.94 |
| runtime | 2 | 201,879 | 201,879-201,879 | 38.42 | 50.29 |
| caller | 2 | 189,876 | 189,876-189,876 | 37.64 | 66.32 |
| external | 2 | 204,147 | 204,147-204,147 | 38.01 | 51.21 |
| runtime | 4 | 182,506 | 182,506-182,506 | 42.03 | 53.96 |
| caller | 4 | 179,158 | 179,158-179,158 | 43.07 | 53.61 |
| external | 4 | 178,762 | 178,762-178,762 | 43.78 | 54.12 |
| runtime | 8 | 156,254 | 156,254-156,254 | 44.63 | 62.01 |
| caller | 8 | 161,117 | 161,117-161,117 | 43.69 | 57.60 |
| external | 8 | 159,144 | 159,144-159,144 | 42.37 | 57.98 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.054 | 0.150 | 0.204 | 16.138 | 0.176 |
| caller | 1 | 0.058 | 0.007 | 0.065 | 15.741 | 0.092 |
| external | 1 | 0.057 | 0.147 | 0.204 | 15.608 | 0.160 |
| runtime | 2 | 0.068 | 0.169 | 0.237 | 8.634 | 0.210 |
| caller | 2 | 0.066 | 0.151 | 0.216 | 11.946 | 0.160 |
| external | 2 | 0.065 | 0.164 | 0.229 | 8.404 | 0.204 |
| runtime | 4 | 0.098 | 0.377 | 0.475 | 9.175 | 0.210 |
| caller | 4 | 0.129 | 0.209 | 0.338 | 9.649 | 0.201 |
| external | 4 | 0.110 | 0.271 | 0.381 | 9.523 | 0.251 |
| runtime | 8 | 0.193 | 0.483 | 0.675 | 10.397 | 0.317 |
| caller | 8 | 0.158 | 0.455 | 0.613 | 12.084 | 0.272 |
| external | 8 | 0.151 | 0.587 | 0.738 | 10.583 | 0.288 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
