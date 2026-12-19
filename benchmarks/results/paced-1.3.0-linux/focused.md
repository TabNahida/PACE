# Linux HTTP/1.1 proxy measurements · Four Host routing workloads

Measured on `Linux-7.3.4+deb13-amd64-x86_64-with-glibc2.41`. See [builds, limitations and scope](README.md).

All 80 trials verified 182,096,949 measured responses. There were zero recorded errors. The largest deviation of either origin from a 50% request share was 0.0001 percentage points.

Each row shows the median of five 30 s trials and the minimum and maximum throughput. Percentiles use the merged client histogram for each trial. CPU is front-end CPU time per measured request. RSS sums process high-water marks, so it can count shared pages more than once. Headers are the mean response head size in bytes per measured response. Reuse counts origin requests served on an existing connection, including warmup. See [methodology and interpretation](README.md).

Origin % is the busiest two-vCPU origin process across the five trials (overall maximum 76.5%). Client % is the busiest single-vCPU load process (overall maximum 75.5%).

## Origin and client headroom

These 6 preflight trials ran for 3 s with four front-end workers and 256 connections. They are excluded from the main results. Utilization refers to the busiest origin and load process.

| Body B | Front end | Origin % | Client % |
|--:|:--|--:|--:|
| 4,096 | `paced-epoll` | 64.3 | 50.9 |
| 4,096 | `paced-io_uring` | 69.1 | 57.7 |
| 4,096 | `nginx` | 58.6 | 47.1 |
| 65,536 | `paced-epoll` | 66.4 | 62.7 |
| 65,536 | `paced-io_uring` | 48.6 | 47.5 |
| 65,536 | `nginx` | 65.1 | 61.5 |

## Host routing, 4,096 B, 32 connections

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | Headers B | Reuse % | Origin % | Client % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 1 | `paced-epoll` | 34,965 | 32,698–35,909 | 890 | 1268 | 1320 | 28.60 | 6.64 | 177.0 | 99.99697 | 24.0 | 17.3 |
| 1 | `paced-io_uring` | 43,976 | 42,345–46,398 | 712 | 774 | 794 | 22.71 | 6.82 | 177.0 | 99.99721 | 26.8 | 19.4 |
| 1 | `nginx` | 32,164 | 31,187–32,946 | 995 | 1079 | 1155 | 31.08 | 17.61 | 199.0 | 99.99629 | 18.6 | 14.1 |
| 1 | `pingora` | 11,757 | 11,185–12,378 | 2803 | 3060 | 3306 | 85.02 | 9.74 | 177.0 | 99.99093 | 10.6 | 9.2 |
| 4 | `paced-epoll` | 134,014 | 120,218–139,802 | 231 | 370 | 406 | 29.84 | 6.93 | 177.0 | 99.99862 | 71.0 | 53.7 |
| 4 | `paced-io_uring` | 142,853 | 136,783–149,302 | 236 | 294 | 323 | 27.96 | 7.17 | 177.0 | 99.99886 | 69.0 | 57.8 |
| 4 | `nginx` | 115,875 | 109,282–120,597 | 283 | 403 | 423 | 34.47 | 37.64 | 199.0 | 99.99865 | 63.1 | 52.9 |
| 4 | `pingora` | 39,659 | 38,468–41,319 | 795 | 1138 | 1273 | 99.68 | 10.34 | 177.0 | 99.99730 | 27.8 | 24.8 |

## Host routing, 4,096 B, 256 connections

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | Headers B | Reuse % | Origin % | Client % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `paced-epoll` | 132,811 | 131,672–143,084 | 1861 | 2674 | 2987 | 30.11 | 14.31 | 177.0 | 99.99303 | 66.8 | 52.3 |
| 4 | `paced-io_uring` | 178,540 | 174,458–181,233 | 1430 | 1623 | 1799 | 22.38 | 16.52 | 177.0 | 99.99054 | 76.5 | 58.7 |
| 4 | `nginx` | 117,593 | 108,052–122,790 | 2207 | 2494 | 2732 | 33.99 | 39.57 | 199.0 | 99.99108 | 63.7 | 47.6 |
| 4 | `pingora` | 40,492 | 39,023–41,455 | 6235 | 9909 | 11542 | 97.38 | 34.27 | 177.0 | 99.97869 | 28.4 | 25.3 |

## Host routing, 65,536 B, 32 connections

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | Headers B | Reuse % | Origin % | Client % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `paced-epoll` | 61,330 | 51,672–63,646 | 483 | 852 | 921 | 63.44 | 7.36 | 178.0 | 99.99739 | 66.5 | 67.2 |
| 4 | `paced-io_uring` | 52,293 | 50,888–56,186 | 594 | 821 | 924 | 76.01 | 8.72 | 178.0 | 99.99670 | 66.5 | 56.6 |
| 4 | `nginx` | 63,374 | 53,800–65,205 | 515 | 673 | 723 | 63.00 | 37.95 | 200.0 | 99.99700 | 69.5 | 75.5 |
| 4 | `pingora` | 16,056 | 13,028–18,356 | 1977 | 2822 | 3184 | 244.04 | 10.71 | 178.0 | 99.99344 | 24.0 | 23.8 |
