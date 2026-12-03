# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 96,101 | 96,101-96,101 | 82.22 | 98.89 |
| caller | 1 | 100,542 | 100,542-100,542 | 78.47 | 92.46 |
| external | 1 | 77,360 | 77,360-77,360 | 100.32 | 127.28 |
| runtime | 2 | 137,825 | 137,825-137,825 | 47.06 | 71.84 |
| caller | 2 | 160,600 | 160,600-160,600 | 48.48 | 60.01 |
| external | 2 | 161,759 | 161,759-161,759 | 48.27 | 58.72 |
| runtime | 4 | 184,187 | 184,187-184,187 | 37.80 | 54.30 |
| caller | 4 | 192,191 | 192,191-192,191 | 38.22 | 58.70 |
| external | 4 | 160,782 | 160,782-160,782 | 45.16 | 61.22 |
| runtime | 8 | 159,994 | 159,994-159,994 | 43.96 | 59.57 |
| caller | 8 | 152,553 | 152,553-152,553 | 45.67 | 61.50 |
| external | 8 | 152,884 | 152,884-152,884 | 47.34 | 61.61 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.173 | 0.173 | 0.346 | 17.990 | 0.227 |
| caller | 1 | 0.122 | 0.002 | 0.125 | 16.810 | 0.090 |
| external | 1 | 0.101 | 0.133 | 0.234 | 21.790 | 0.182 |
| runtime | 2 | 0.141 | 0.204 | 0.345 | 13.101 | 0.204 |
| caller | 2 | 0.171 | 0.125 | 0.296 | 10.580 | 0.180 |
| external | 2 | 0.179 | 0.167 | 0.346 | 10.655 | 0.215 |
| runtime | 4 | 0.231 | 0.286 | 0.517 | 9.763 | 0.235 |
| caller | 4 | 0.191 | 0.189 | 0.380 | 9.176 | 0.224 |
| external | 4 | 0.228 | 0.296 | 0.524 | 10.467 | 0.255 |
| runtime | 8 | 0.307 | 0.579 | 0.886 | 10.577 | 0.278 |
| caller | 8 | 0.337 | 0.452 | 0.789 | 11.472 | 0.284 |
| external | 8 | 0.393 | 0.520 | 0.913 | 11.401 | 0.293 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
