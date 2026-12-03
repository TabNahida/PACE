# PACE worker/execution scaling

1 trials per cell, 8 fixed clients, 64-byte messages, 2000 measured + 200 warmup requests/client.

PACE-only loopback echo with one listening port per worker. These results are separate from the Asio/libuv comparison.

| Mode | Workers | Requests/s median | Requests/s min-max | p50 us median | p99 us median |
|---|---:|---:|---:|---:|---:|
| runtime | 1 | 106,147 | 106,147-106,147 | 54.86 | 120.36 |
| caller | 1 | 107,724 | 107,724-107,724 | 54.03 | 118.21 |
| external | 1 | 106,871 | 106,871-106,871 | 54.47 | 116.70 |
| runtime | 2 | 125,891 | 125,891-125,891 | 42.67 | 94.05 |
| caller | 2 | 144,352 | 144,352-144,352 | 38.70 | 76.38 |
| external | 2 | 190,164 | 190,164-190,164 | 40.51 | 51.52 |
| runtime | 4 | 164,834 | 164,834-164,834 | 43.52 | 59.91 |
| caller | 4 | 168,314 | 168,314-168,314 | 43.29 | 59.28 |
| external | 4 | 172,478 | 172,478-172,478 | 42.71 | 57.51 |
| runtime | 8 | 152,297 | 152,297-152,297 | 48.74 | 60.76 |
| caller | 8 | 166,142 | 166,142-166,142 | 43.87 | 57.84 |
| external | 8 | 170,361 | 170,361-170,361 | 42.95 | 57.30 |

Lifecycle times below are medians in milliseconds; raw JSON also preserves every range and trial.

| Mode | Workers | Setup ms | Launch ms | Startup sum ms | Clients/warmup ms | Shutdown ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| runtime | 1 | 0.095 | 0.135 | 0.230 | 15.969 | 0.229 |
| caller | 1 | 0.071 | 0.003 | 0.073 | 15.751 | 0.096 |
| external | 1 | 0.057 | 0.163 | 0.220 | 16.090 | 0.162 |
| runtime | 2 | 0.070 | 0.252 | 0.321 | 12.686 | 0.204 |
| caller | 2 | 0.073 | 0.195 | 0.268 | 11.440 | 0.160 |
| external | 2 | 0.072 | 0.170 | 0.242 | 9.194 | 0.210 |
| runtime | 4 | 0.092 | 0.322 | 0.414 | 10.231 | 0.235 |
| caller | 4 | 0.094 | 0.233 | 0.327 | 10.482 | 0.190 |
| external | 4 | 0.101 | 0.232 | 0.333 | 9.490 | 0.217 |
| runtime | 8 | 0.141 | 0.439 | 0.580 | 10.975 | 0.288 |
| caller | 8 | 0.150 | 0.493 | 0.643 | 10.745 | 0.283 |
| external | 8 | 0.141 | 0.442 | 0.583 | 10.288 | 0.281 |

- Separate PACE-only workload: one port per worker with fixed, evenly balanced persistent clients; no Asio/libuv comparison
- Clients, coordinator and server run on one host and contend for CPU; this is not an isolated server-capacity or linear-scaling estimate
- Changing workers also changes connections per reactor while total clients and requests stay fixed; workers are never inferred from CPU count
- All modes use the same coordinator plus one blocking thread per client; caller mode reduces spawned reactor threads, not the N active reactor threads
- Startup and steady-state windows are separate; warmup and startup are excluded from throughput, but client scheduling and join overhead are included
- TCP_NODELAY, pipeline=1 and loopback echo do not establish HTTP, accept balancing, remote-network or mixed-workload performance
- No CPU affinity or frequency controls are applied; run benchmarks sequentially on an otherwise idle host and inspect trial spread
- Source hashes describe files at runner invocation, not proof that a supplied binary was built from them; retain the compiler command with results
