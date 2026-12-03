# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 97,624 | 97,624-97,624 | 81.03 | 95.35 |
| caller | 1 | 98,897 | 98,897-98,897 | 79.45 | 103.97 |
| external | 1 | 91,774 | 91,774-91,774 | 85.73 | 102.66 |
| runtime | 2 | 166,633 | 166,633-166,633 | 46.04 | 64.51 |
| caller | 2 | 128,446 | 128,446-128,446 | 55.13 | 80.72 |
| external | 2 | 169,830 | 169,830-169,830 | 46.30 | 56.98 |
| runtime | 4 | 159,259 | 159,259-159,259 | 38.54 | 63.20 |
| caller | 4 | 180,270 | 180,270-180,270 | 42.82 | 58.55 |
| external | 4 | 158,519 | 158,519-158,519 | 48.97 | 62.60 |
| runtime | 8 | 161,111 | 161,111-161,111 | 46.79 | 61.60 |
| caller | 8 | 167,933 | 167,933-167,933 | 44.07 | 57.24 |
| external | 8 | 165,123 | 165,123-165,123 | 44.42 | 57.67 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.207 | 0.166 | 0.373 | 17.580 | 0.202 |
| caller | 1 | 0.112 | 0.003 | 0.115 | 21.010 | 0.088 |
| external | 1 | 0.103 | 0.129 | 0.233 | 18.511 | 0.255 |
| runtime | 2 | 0.141 | 0.180 | 0.321 | 10.248 | 0.220 |
| caller | 2 | 0.214 | 0.100 | 0.315 | 13.226 | 0.188 |
| external | 2 | 0.128 | 0.165 | 0.293 | 10.056 | 0.217 |
| runtime | 4 | 0.235 | 0.297 | 0.532 | 10.774 | 0.251 |
| caller | 4 | 0.196 | 0.242 | 0.437 | 10.374 | 0.218 |
| external | 4 | 0.203 | 0.333 | 0.535 | 10.654 | 0.251 |
| runtime | 8 | 0.311 | 0.673 | 0.984 | 11.017 | 0.273 |
| caller | 8 | 0.331 | 0.506 | 0.838 | 10.195 | 0.290 |
| external | 8 | 0.349 | 0.505 | 0.854 | 11.695 | 0.328 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
