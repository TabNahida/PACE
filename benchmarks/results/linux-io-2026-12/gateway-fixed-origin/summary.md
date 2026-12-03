# Linux I/O paired trials

| Variant | Suite | Workload | Metric | Median | Min | Max | Trials |
|:--|:--|:--|:--|--:|--:|--:|--:|
| candidate-epoll | http-gateway | proxy / 1 worker / nginx | p50_us | 1,037.420 | 991.252 | 1,214.860 | 5 |
| candidate-epoll | http-gateway | proxy / 1 worker / nginx | p99_us | 1,215.660 | 1,142.490 | 1,549.030 | 5 |
| candidate-epoll | http-gateway | proxy / 1 worker / nginx | requests_per_second | 30,593.400 | 26,036.500 | 32,115.400 | 5 |
| candidate-uring | http-gateway | proxy / 1 worker / nginx | p50_us | 1,049.680 | 1,045.880 | 1,110.030 | 5 |
| candidate-uring | http-gateway | proxy / 1 worker / nginx | p99_us | 1,244.180 | 1,198.440 | 1,484.010 | 5 |
| candidate-uring | http-gateway | proxy / 1 worker / nginx | requests_per_second | 29,471.600 | 28,634.500 | 30,305.000 | 5 |
| parent-epoll | http-gateway | proxy / 1 worker / nginx | p50_us | 1,016.360 | 995.749 | 1,079.440 | 5 |
| parent-epoll | http-gateway | proxy / 1 worker / nginx | p99_us | 1,183.270 | 1,138.560 | 1,262.710 | 5 |
| parent-epoll | http-gateway | proxy / 1 worker / nginx | requests_per_second | 31,222.500 | 29,383.700 | 32,017.500 | 5 |
| parent-uring | http-gateway | proxy / 1 worker / nginx | p50_us | 1,049.810 | 1,016.720 | 1,093.420 | 5 |
| parent-uring | http-gateway | proxy / 1 worker / nginx | p99_us | 1,233.810 | 1,191.410 | 1,468.300 | 5 |
| parent-uring | http-gateway | proxy / 1 worker / nginx | requests_per_second | 30,095.500 | 28,528.800 | 31,243.600 | 5 |
