<!-- source-hash: 912802ee602f -->
# PACE 1.2.0 资源档位性能矩阵

[English](resource-profiles.md) · [性能](README.zh.md) · [选择档位](../tutorial/18-resource-profiles.zh.md)

默认的 `throughput` 为持续流量保留更多可复用的缓冲，但在这组测试里没有稳定获得最高吞吐。以保留 UDP 小包为例，每个 64 字节结果都持有 64 KiB 窗口，分配和初始化这些窗口需要 CPU 时间。其他三档会收紧结果容量。在这个场景中，`throughput` 的单包 CPU 时间约为 `low-memory` 的两倍，每秒完成的包反而更少。

混合流量可从 `balanced` 开始测试。大消息后有内存压力时试用 `low-memory`，大量并发 DNS 查询可试用 `low-cpu`。TLS 和 HTTP 短请求的差距较小，建议按实际并发量复测并对照 P99。

## 测量结果

每行取 12 个独立进程的中位数。单次 CPU 时间包括回环两端和校验，RSS 是整个进程的常驻内存。P50、P99 是往返延迟，吞吐是每秒完成的操作数。请在同一负载内横向比较。

### UDP · 保留 1,024 个 64 B 小包

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 9.038 | 66.11 | 8.52 | 25.71 | 100,396 |
| `balanced` | 5.143 | 2.01 | 5.88 | 18.33 | 153,930 |
| `low-memory` | 4.528 | 1.99 | 5.38 | 12.62 | 176,138 |
| `low-cpu` | 4.600 | 1.99 | 5.38 | 13.19 | 171,872 |

### DNS over TCP · 每批 64 条查询

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 1.761 | 6.25 | 121.21 | 227.31 | 380,626 |
| `balanced` | 1.459 | 6.28 | 102.27 | 152.83 | 441,610 |
| `low-memory` | 1.811 | 6.25 | 122.50 | 205.88 | 379,697 |
| `low-cpu` | 0.894 | 6.30 | 55.33 | 132.81 | 647,138 |

### HTTP/1.1 · keep-alive

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 7.559 | 5.98 | 10.75 | 30.23 | 87,219 |
| `balanced` | 7.874 | 5.97 | 11.00 | 32.04 | 82,826 |
| `low-memory` | 7.432 | 5.98 | 10.75 | 27.33 | 88,430 |
| `low-cpu` | 7.819 | 5.97 | 11.08 | 35.33 | 82,273 |

### HTTP/2 · 64 B，16 路并发回显

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 21.567 | 16.65 | 333.92 | 598.58 | 39,497 |
| `balanced` | 21.150 | 13.64 | 329.38 | 548.33 | 40,506 |
| `low-memory` | 20.966 | 13.65 | 326.85 | 546.29 | 41,345 |
| `low-cpu` | 21.051 | 16.68 | 329.08 | 573.92 | 40,190 |

### TLS 1.3 · 1,024 B 回显

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 8.853 | 13.82 | 12.29 | 29.04 | 76,055 |
| `balanced` | 8.806 | 11.82 | 12.33 | 27.79 | 76,903 |
| `low-memory` | 8.806 | 11.83 | 12.29 | 28.00 | 76,865 |
| `low-cpu` | 8.888 | 13.83 | 12.29 | 28.52 | 76,277 |

### WebSocket · 突发后的 64 B 回显

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 7.135 | 32.06 | 10.58 | 28.08 | 88,485 |
| `balanced` | 7.137 | 31.31 | 10.56 | 28.27 | 88,341 |
| `low-memory` | 7.064 | 6.91 | 10.50 | 25.08 | 89,515 |
| `low-cpu` | 7.136 | 32.06 | 10.50 | 26.54 | 89,205 |

### WebSocket · 连续 60,000 B 回显

| 档位 | CPU µs/次 | RSS MiB | P50 µs | P99 µs | 吞吐 次/秒 |
|:--|--:|--:|--:|--:|--:|
| `throughput` | 22.904 | 32.17 | 25.00 | 62.94 | 34,263 |
| `balanced` | 23.016 | 35.23 | 25.29 | 60.27 | 34,069 |
| `low-memory` | 22.411 | 6.94 | 23.62 | 49.87 | 36,800 |
| `low-cpu` | 22.440 | 32.17 | 24.65 | 52.31 | 36,049 |

## 等待和传输结束后的常驻内存

| 负载，MiB | throughput | balanced | low-memory | low-cpu |
|:--|--:|--:|--:|--:|
| 128 个 UDP 套接字等待接收 | 10.20 | 10.20 | 2.25 | 2.25 |
| 96 对 HTTP/2 连接传输 130 KiB + 7 B 后 | 71.36 | 56.78 | 15.66 | 71.57 |
| 96 对 WebSocket 连接传输 60,000 B 后 | 32.06 | 31.31 | 6.91 | 32.06 |

## 复现矩阵

测试环境为 Apple M6、macOS 27.2.1 arm64、kqueue、Apple Clang 21、OpenSSL 和 C++20 Release。每轮轮换档位。UDP 小包取峰值 RSS，HTTP/2 在逐个预热后取样，WebSocket 在四次恢复小消息后或连续大消息后取样，其他行在被测阶段结束时取样。DNS 从每条查询开始执行时计时。延迟列取各进程百分位数的中位数。本机单反应器回环没有设置 CPU 配额，调度、分配器和系统会影响绝对值。

```sh
xmake f -c -m release --components=y --http1=y --http2=y --tls=y --dns=y --websocket=y --profiling=n --sanitizers=n -y
xmake -y
python3 scripts/compare_resource_profiles.py --bin-dir build/macosx/arm64/release \
  --probes udp udp_parked http1 h2 tls websocket dns_cpu --rounds 12 \
  --output build/matrix.json
```

从仓库根目录执行，按平台调整二进制目录。[原始数据](../../benchmarks/results/profiles-1.2.0/matrix.json) · [负载和计数器](../../benchmarks/components.md#resource-profiles) · [帧缓存和分配代价](../../benchmarks/results/low-cpu-2026-12-12/README.md)
