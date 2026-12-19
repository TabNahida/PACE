# Reading fixed-length HTTP/1 responses

24 trials verified 33,258,862 responses. Each build ran 6 times for 30 s in alternating order, using the same origins, clients, CPU assignments and Host route. Values show medians before and after the change. The last column counts pairs where the new build completed more requests per second. See [methodology](README.md).

| Body B | Workers | Connections | Backend | Req/s | Δ req/s | p99 µs | CPU µs/req | RSS MiB | Faster |
|--:|--:|--:|:--|--:|--:|--:|--:|--:|--:|
| 65,536 | 4 | 32 | epoll | 43,232 → 59,671 | +38.02% | 1641 → 920.5 | 92.20 → 66.58 | 13.25 → 7.46 | 6/6 |
| 65,536 | 4 | 32 | io_uring | 35,863 → 48,712 | +35.83% | 1297 → 1098.5 | 111.55 → 81.93 | 16.95 → 8.72 | 6/6 |
