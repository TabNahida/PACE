# Controlled-load feature trials

99 trials completed 5,144,448 verified requests with zero errors and no client reconnections. Each row gives medians over 3 trials of 20 s. Range is the minimum and maximum completed requests per elapsed second. Compare cost and latency at the offered rate. These rates do not estimate capacity.

Service time starts when a client dispatches a request and ends after it checks the entire response. Scheduled p99 also includes late dispatch. Reuse and proxy hit percentages pool the measured origin counts after warmup. A dash means the metric does not apply or no request reached an origin. RSS adds process high-water marks. The CPU accounting tick is 10 ms, which limits precision at low rates. See [setup and limitations](README.md).

## HTTP/2 recheck

The 12 additional trials verified 960,000 requests with zero errors and no client reconnections. Only the paced executable changed. These trials ran after the original series. The unchanged nginx and Pingora rows show run-to-run variation. The initial HTTP/2 measurements below remain separate.

| Workers | Front end | Req/s | Service p50 µs | Service p99 µs | Scheduled p99 µs |
|--:|:--|--:|--:|--:|--:|
| 4 | `epoll` | 3,992.0 → 3,999.7 | 1,285 → 1,118 | 41,410 → 2,502 | 42,723 → 4,321 |
| 4 | `io_uring` | 3,930.2 → 3,999.6 | 882 → 1,212 | 45,185 → 2,588 | 852,481 → 4,322 |
| 4 | `nginx` | 3,999.9 → 3,999.8 | 837 → 827 | 1,905 → 2,021 | 3,911 → 3,947 |
| 4 | `pingora` | 3,999.7 → 3,999.8 | 1,103 → 1,095 | 2,659 → 2,522 | 4,788 → 4,857 |

## `plain`, 32 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,999.8 | 3,999.7–3,999.9 | 87 | 129 | 159 | 1,208 | 24.75 | 13.96 | 99.9975 | — |
| 4 | `io_uring` | 3,999.8 | 3,999.8–3,999.8 | 88 | 128 | 157 | 1,254 | 25.00 | 14.06 | 99.9963 | — |
| 4 | `nginx` | 3,999.8 | 3,999.8–3,999.8 | 88 | 130 | 167 | 1,277 | 24.38 | 36.84 | 99.9958 | — |
| 4 | `pingora` | 3,999.8 | 3,999.8–3,999.9 | 95 | 153 | 186 | 1,251 | 40.00 | 22.23 | 99.9983 | — |

## `tls`, 32 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,999.8 | 3,999.7–3,999.9 | 91 | 128 | 157 | 1,202 | 29.00 | 19.21 | 99.9946 | — |
| 4 | `io_uring` | 3,999.8 | 3,999.8–3,999.8 | 100 | 152 | 182 | 1,211 | 31.00 | 17.87 | 99.9954 | — |
| 4 | `nginx` | 3,999.8 | 3,999.8–3,999.8 | 100 | 150 | 177 | 1,213 | 28.25 | 64.36 | 99.9975 | — |
| 4 | `pingora` | 3,999.8 | 3,999.7–3,999.8 | 98 | 152 | 195 | 1,221 | 43.25 | 22.80 | 100.0000 | — |

## `h2`, 4 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,992.0 | 3,991.9–3,992.2 | 1,285 | 9,135 | 41,410 | 42,723 | 107.12 | 19.61 | 99.9946 | — |
| 4 | `io_uring` | 3,930.2 | 3,847.7–3,961.6 | 882 | 41,940 | 45,185 | 852,481 | 83.75 | 21.62 | 99.9921 | — |
| 4 | `nginx` | 3,999.9 | 3,999.8–3,999.9 | 837 | 1,534 | 1,905 | 3,911 | 94.12 | 56.32 | 99.9958 | — |
| 4 | `pingora` | 3,999.7 | 3,999.5–3,999.8 | 1,103 | 1,981 | 2,659 | 4,788 | 151.25 | 20.64 | 99.9717 | — |

## `upload`, 32 connections, 320 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 319.9 | 319.9–320.0 | 830 | 1,914 | 2,388 | 5,978 | 496.88 | 15.82 | 99.9531 | — |
| 4 | `io_uring` | 319.9 | 319.9–320.0 | 1,192 | 2,275 | 2,829 | 5,841 | 595.31 | 15.80 | 100.0000 | — |
| 4 | `nginx` | 320.0 | 319.9–320.0 | 1,191 | 2,059 | 2,512 | 5,655 | 515.62 | 40.20 | 99.9896 | — |
| 4 | `pingora` | 319.9 | 319.9–320.0 | 1,179 | 1,956 | 2,418 | 5,799 | 643.75 | 22.01 | 100.0000 | — |

## `slow`, 32 connections, 64 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 63.1 | 63.1–63.1 | 329,568 | 334,703 | 342,860 | 343,061 | 554.69 | 22.46 | 100.0000 | — |
| 4 | `io_uring` | 63.1 | 63.1–63.1 | 329,773 | 333,909 | 343,311 | 344,352 | 609.38 | 25.77 | 100.0000 | — |
| 4 | `nginx` | 63.1 | 63.1–63.1 | 328,957 | 333,470 | 336,677 | 336,943 | 343.75 | 46.29 | 100.0000 | — |
| 4 | `pingora` | 63.1 | 63.1–63.2 | 329,145 | 333,275 | 336,025 | 336,639 | 570.31 | 28.10 | 100.0000 | — |

## `persistent`, 512 connections, 51.2 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 51.2 | 51.2–51.2 | 639 | 955 | 1,186 | 10,036 | 205.08 | 28.89 | 100.0000 | — |
| 4 | `io_uring` | 51.2 | 51.2–51.2 | 644 | 980 | 1,164 | 5,669 | 224.61 | 27.25 | 100.0000 | — |
| 4 | `nginx` | 51.2 | 51.2–51.2 | 651 | 966 | 1,136 | 5,627 | 205.08 | 46.31 | 100.0000 | — |
| 4 | `pingora` | 51.2 | 51.2–51.2 | 818 | 1,203 | 1,430 | 5,960 | 429.69 | 70.29 | 100.0000 | — |

## `static`, 32 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,999.8 | 3,999.8–3,999.9 | 46 | 84 | 108 | 1,266 | 14.38 | 13.67 | — | — |
| 4 | `io_uring` | 3,999.8 | 3,999.8–3,999.8 | 47 | 83 | 105 | 1,252 | 15.25 | 13.96 | — | — |
| 4 | `nginx` | 3,999.8 | 3,999.8–3,999.9 | 44 | 81 | 112 | 1,316 | 14.38 | 39.16 | — | — |

## `static_cached`, 32 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,999.8 | 3,999.8–3,999.8 | 42 | 77 | 101 | 1,262 | 11.62 | 15.56 | — | — |
| 4 | `io_uring` | 3,999.8 | 3,999.8–3,999.9 | 41 | 74 | 99 | 1,235 | 12.50 | 13.98 | — | — |
| 4 | `nginx` | 3,999.8 | 3,999.8–3,999.9 | 42 | 78 | 104 | 1,332 | 12.25 | 38.29 | — | — |

## `proxy_cached`, 32 connections, 4000 scheduled requests/s

| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | CPU µs/req | RSS MiB | Reuse % | Proxy hit % |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| 4 | `epoll` | 3,999.8 | 3,999.8–3,999.8 | 41 | 74 | 97 | 1,329 | 12.12 | 13.96 | — | 100.0000 |
| 4 | `io_uring` | 3,999.8 | 3,999.8–3,999.9 | 41 | 72 | 98 | 1,185 | 13.00 | 14.17 | — | 100.0000 |
| 4 | `nginx` | 3,999.8 | 3,999.7–3,999.8 | 47 | 83 | 105 | 1,235 | 15.25 | 48.08 | — | 100.0000 |
