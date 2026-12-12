<!-- source-hash: fc21da3816c4 -->
# 性能

[English](README.md) · [文档](../README.zh.md)

PACE 公布的每一个数字，连同得出它的方法和背后的原始数据。

## 报告

| 报告 | 测量内容 | 最新一次 |
|:--|:--|:--|
| [资源档位矩阵](resource-profiles.zh.md) | 四档单次 CPU 时间、RSS、P50、P99 与吞吐 | 1.2.0，macOS arm64 |
| [运行时与网络热路径](runtime.zh.md) | 任务、yield、post、定时器、取消和就绪通知的开销；路由；工作线程扩展 | PACE 0.6.1，macOS arm64 |
| [TCP 回显](tcp.zh.md) | Linux 上的 PACE、Asio、libuv、Tokio 和 Go；macOS 上的三种 C/C++ 实现 | Linux `bb662d2a`，macOS `8dcf70cc` |
| [HTTP 网关](http-gateway.zh.md) | 静态文件、缓存和反向代理，与 nginx 对比 | [`bb662d2a`，Linux x86_64](comparisons.zh.md#http-网关) |
| [协议](protocols.zh.md) | HTTP/1 响应完成、WebSocket 分帧、HTTP/2 与 HTTP/3 处理函数的并发、QUIC 吞吐量 | Linux x86_64 和 macOS arm64 |
| [外部实现对比](comparisons.zh.md) | TCP 与 WebSocket 回显、HTTP/1.1–3、QUIC 传输、TLS 握手和 HTTP 网关 | `bb662d2a`，Linux x86_64 |
| [历史](history/README.zh.md) | 早期的研究以及由此带来的优化 | |

12 月 7 日的 Linux 测量新增了 Rust、Go 和 Node.js 实现，以及 Boost.Beast 和 uWebSockets。报告列出每种实现的中位数和各轮范围，并与 12 月 6 日同一虚拟机上的 PACE 数据对照。macOS 的 TCP 回显及协程数据仍来自 12 月 6 日的 Apple M6 测量。[Linux 测量记录](../../benchmarks/results/external-peers-2026-12/README.zh.md) · [macOS 基线](../../benchmarks/results/perf-2026-12-macos-arm64/README.md)

[12 月 CPU 路径测量](../../benchmarks/results/cpu-paths-2026-12/README.zh.md)在 macOS arm64 和 Linux x86_64 上将
任务分配、HTTP 解析及 TLS、QUIC 保护与直接父版本对比。报告包含原始试次、两种密码学提供方的构建结果和 CPU 调度原型。

## 1.0 基线

2026 年 11 月 27 日测量了 PACE 0.6.1，作为 1.0 工作的基准：每个重写协议或运行时的阶段都在同一台机器上与它对比。
包含所有测试套件和每次试验的完整记录见
[`benchmarks/results/baseline-0.6.1-macos-arm64/`](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md)。

| 测试套件 | 主要结果 | 报告 |
|:--|:--|:--|
| 调度器 | `yield` 5.0 ns，`post` 7.4 ns，任务 spawn 与完成 18.3 ns | [运行时](runtime.zh.md#调度器组件) |
| 取消 | 取消一个等待的 p50 为 250 ns，另有 65,536 个注册时不变 | [运行时](runtime.zh.md#反应器与取消延迟) |
| TCP 回显 | 227,410 req/s，p50 31.7 µs（Asio 190,933；libuv 248,687） | [TCP](tcp.zh.md) |
| WebSocket | 64 字节消息每秒 98,532 次往返，p50 9.2 µs | [记录](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md) |
| HTTP/2 与 HTTP/3 | 16 个请求，每个处理函数等待 10 ms：8 个处理函数并发时 24.6 ms（h2）和 25.6 ms（h3），1 个时 188 ms | [记录](../../benchmarks/results/baseline-0.6.1-macos-arm64/README.md) |

最初的 macOS 测量跳过了 QUIC 传输和 nginx 网关套件。
[Linux 0.6.1 基线](../../benchmarks/results/baseline-0.6.1-linux-x86_64/README.md)包含这两项。
[12 月传输测量](../../benchmarks/results/quic-throughput-2026-12/README.zh.md)重新构建 0.6.1，在两台主机上
对比 QUIC，并复测了 Linux 网关矩阵。

## 1.0 与基线对比

2026 年 12 月 5 日在两台基线主机上测量了 PACE 1.0.0-rc.1 与 0.6.1 的对比，0.6.1 在同一会话中由同一个运行脚本重新
测量。记录保留了所有测试套件和每次试验、对每个有变化的套件交替进行的复测，以及 Linux 上回退项的 `perf` 剖析：
[Linux x86_64](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/README.md) ·
[macOS arm64](../../benchmarks/results/release-1.0.0-rc.1-macos-arm64/README.md)。
表中数值为同一会话的中位数，0.6.1 → 1.0.0-rc.1。只有当两个版本的试验范围不重叠、且中位数相差至少 3% 时，记录才
认定发生了变化。

| 测试套件 | Linux x86_64 | macOS arm64 |
|:--|:--|:--|
| 调度器 | `yield` 20.0 → 22.4 ns，`post` 23.1 → 26.9 ns，任务 spawn 与完成 46.0 → 31.8 ns | `yield` 4.7 → 4.6 ns，`post` 7.2 → 5.7 ns，任务 spawn 与完成 18.0 → 11.1 ns |
| 取消 | 取消一个等待的 p50 为 780 → 799 ns；另有 65,536 个注册时 1,010 → 1,015 ns | 250 → 250 ns，有无 65,536 个其他注册都一样 |
| TCP 回显 | 106,724 → 107,780 req/s，p50 54.1 → 53.5 µs | 237,351 → 237,246 req/s，p50 30.8 → 30.8 µs |
| WebSocket | 64 字节消息每秒 78,843 → 80,179 次往返 | 每秒 104,715 → 105,082 次往返 |
| HTTP/2 与 HTTP/3 | 16 个各等待 10 ms 的请求、8 个处理函数：20.9 → 20.9 ms（h2），22.6 → 21.6 ms（h3） | 24.9 → 24.9 ms（h2），26.3 → 25.6 ms（h3） |
| QUIC 传输 | 批量传输 118.7 → 141.6 MiB/s；64 字节往返 p99 114.4 → 84.8 µs | 批量传输 220.6 → 235.6 MiB/s；64 字节往返 p50 53.5 → 61.3 µs |
| HTTP 网关对比 nginx 1.26.3，1 个工作线程 | 静态文件：epoll 25,527 req/s、io_uring 36,095，nginx 32,370。不缓存的代理：17,902 和 26,287，nginx 31,205。缓存的代理：45,544 和 62,683，nginx 26,413 | 未测量（仅限 Linux） |

在两台主机上，TCP 回显、WebSocket、HTTP/2 与 HTTP/3 并发、工作线程扩展和取消都与 0.6.1 相差在噪声以内。改用 PACE
自己的 TLS 后，基于 TLS 的 HTTP/1 请求完成时间缩短 38–69%。落后之处如下：

- **网关。** 在 Linux 上交替进行的九轮测量中，rc.1 的 epoll 前端处理缓存代理的速度比 0.6.1 慢 19%，每个请求多用
  22% 的 CPU；静态文件慢 7%，CPU 多 8%。不缓存的代理与 0.6.1 持平。rc.1 之后，新鲜的缓存命中不再经过代理的流式
  路径。在绑定 CPU 的成对测量中，缓存代理每个请求的 CPU 比 0.6.1 多 7–11%，同一批测量中 rc.1 多 10–15%。其余差距
  来自 HTTP/1 服务本身，普通处理函数每个请求的 CPU 多约 25%：请求在每一层处理函数之间都被移动一次，服务端每个请求
  读取八到十次时钟。两者都修正后，普通处理函数、静态文件和缓存代理每个请求执行的指令数不超过 0.6.1 的 1.01 倍，
  在轮换测量中 CPU 为 0.6.1 的 0.93–1.08 倍。
  [缓存命中的修正](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/README.md#after-the-gateway-cache-hit-fix) ·
  [HTTP/1 的修正](../../benchmarks/results/release-1.0.0-rc.1-linux-x86_64/after-http1-fix/README.md)
- **Linux 上的反应器轮次。** 在成对测量中，`yield`、`post` 和零时长定时器每次操作的开销高 6–12%；现在每一轮还要
  检查套接字完成队列。在 macOS 上 `post` 快 21%，`yield` 不变。
- **在反应器之外创建的任务** 在两台主机上开销高 5–13%，这是帧池的代价，帧池使在反应器上 spawn 任务便宜 31–39%。
- **macOS 上的 QUIC。** PACE 64 字节往返的 p50 仍为 61.3 µs，ngtcp2 为 53.5 µs，与 12 月传输测量一致。峰值
  RSS 在 macOS 上高 35%，在 Linux 上高 5–7%。

有两个探针随 API 冻结而发生了会扭曲对比的变化，已在复测前修正：WebSocket 探针复制了每条回显的负载，QUIC 探针加载
了平台信任库。

## 数字是怎样得出的

- **同一台机器、同一次运行、同一种方法。** 与其他库的对比，只有在双方都于同一台机器、同一次会话中、以相同的
  客户端和设置测得时才会公布。
- **全部保留。** 每份报告都链接到原始数据：每次试验、环境、构建和确切的命令。一次完整会话中的任何试验都不会被
  剔除。
- **中位数及其离散范围。** 表格给出各次试验的中位数，以及观察到的最小值和最大值。延迟百分位数先按每次试验计算，
  再取这些值的中位数。
- **不用 CI 的数字。** 共享的 CI 运行器用来检查正确性和可移植性；它们的计时噪声太大，不能用于任何排名。
- **落后也照实报告。** 其他库更快的地方，报告会如实写明。
- **README 中的图是生成的。** `scripts/render_readme_figures.py` 从 macOS 基线读取核心数字，从 Linux 测量记录读取 TCP 回显及协议对比数据。
  每张图均标出对应的版本、主机和日期，CI 检查图与数据是否一致。

## 运行测量

```sh
xmake f -c -m release -o build/baseline --tls=y --dns=y --quic=y --http2=y --http3=y \
    --benchmarks=y --components=y --scaling=y --protocol_benchmarks=y --tests=n --examples=n -y
xmake -y
python3 scripts/run_baseline.py --source . --build-dir build/baseline \
    --output benchmarks/results/<name> --label "<host description>" --repeats 5
```

[Baseline 工作流](../../.github/workflows/baseline.yml)可以按需在 Linux x86_64、Linux arm64 和 macOS 运行器上
运行同样的测试套件，目的是确认它们仍能运行，而不是公布其计时。
[基准测试程序与运行脚本](../../benchmarks/README.md)

## 参见

- [执行模型](../explanation/execution-model.zh.md)
- [架构](../explanation/architecture.zh.md)
