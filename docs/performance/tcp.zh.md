<!-- source-hash: e5112fe9ef6c -->
# TCP 回显：PACE、Asio 与 libuv

[English](tcp.md) · [性能](README.zh.md)

传输层面的对比：同一个回显负载分别由 PACE、独立版 Asio 和 libuv 提供服务，在同一次运行中使用相同的阻塞式客户端。
TCP 是三个库共同的基础；这不是 HTTP、TLS、DNS 或 QUIC 的评分。

## 2026 年 12 月 · Linux epoll 与 macOS

12 月 6 日，PACE `8dcf70cc`、独立版 Asio 1.34.2 和 libuv 1.52.1 在两台主机上分别运行相同的回显负载。
一个服务线程处理八条持久回环连接。每个阻塞式客户端一次发送一个 64 字节请求，每条连接预热 500 次，再测量 5,000 次。
表中为每种实现五轮的中位数及实测最小值和最大值。

### Linux x86-64 · epoll

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/readme/tcp-echo-dark.svg">
  <img src="../assets/readme/tcp-echo-light.svg" alt="PACE 8dcf70cc 在 Linux epoll 上与 Asio、libuv 的 TCP 回显吞吐量和 p50、p99 延迟" width="100%">
</picture>

在 Debian 13 KVM 虚拟机（16 个 vCPU，Xeon E5-2683 v4）上，PACE 的吞吐量中位数最高，p99 最低。libuv 的 p50 最低。
该构建未启用 `--uring=y`，因此本次回显只测了 epoll。
[Linux 测量记录](../../benchmarks/results/external-perf-2026-12/README.md) · [逐轮数据](../../benchmarks/results/external-perf-2026-12/raw/tcp-echo-epoll/tcp-echo/raw.jsonl)

| 实现 | 请求/秒 | p50 (µs) | p99 (µs) |
|:--|--:|--:|--:|
| PACE | 106,157 [103,778–111,228] | 72.58 [70.92–74.94] | 88.54 [84.56–101.94] |
| Asio | 101,156 [95,769–104,799] | 77.29 [75.34–78.36] | 93.11 [89.92–110.88] |
| libuv | 91,806 [73,634–95,168] | 70.06 [68.34–89.36] | 146.44 [139.47–189.21] |

### macOS arm64

在 Apple M6 上，libuv 的吞吐量中位数比 PACE 高 1.1%，两者各轮的吞吐量范围重叠。
与同一台 Mac 上的 rc.1 记录（237,246 请求/秒）相比，PACE 提高了 9.0%。
[macOS 测量记录](../../benchmarks/results/perf-2026-12-macos-arm64/README.md) · [逐轮数据](../../benchmarks/results/perf-2026-12-macos-arm64/tcp-echo/raw.jsonl)

| 实现 | 请求/秒 | p50 (µs) | p99 (µs) |
|:--|--:|--:|--:|
| PACE | 258,567 [257,456–260,176] | 28.21 [28.12–28.29] | 72.96 [70.00–73.54] |
| Asio | 199,545 [198,824–200,244] | 37.96 [37.62–38.33] | 78.42 [77.50–80.62] |
| libuv | 261,433 [259,359–262,317] | 28.17 [27.92–28.38] | 71.46 [71.08–73.12] |

## PACE 0.6.1 · macOS arm64

一个服务器线程，8 条持久的回环连接，64 字节消息，每条连接同一时间只有一个请求在途；每个库 5 次试验，每次试验中
每条连接计入测量的请求 5,000 个、预热请求 500 个。全部开启 TCP_NODELAY。Asio 1.34.2，libuv 1.52.1。Apple M6，
macOS 27.2，Apple clang 21.0.0，2026 年 11 月 27 日。

| 库 | 请求/秒 | 试验最小–最大 | p50 µs | p95 µs | p99 µs | 进程峰值 MiB |
|:--|--:|--:|--:|--:|--:|--:|
| PACE | 227,410 | 224,496–229,171 | 31.71 | 60.38 | 86.75 | 6.53 |
| Asio | 190,933 | 188,009–192,276 | 39.29 | 68.00 | 90.79 | 6.45 |
| libuv | 248,687 | 246,947–250,917 | 29.12 | 55.79 | 80.50 | 6.42 |

在这台机器上，libuv 的吞吐量比 PACE 高 9%，各个百分位的延迟也都更低；PACE 的吞吐量比 Asio 高 19%。峰值内存是
整个进程的（服务器、客户端和保存的延迟样本），三者相差约 0.1 MiB。
[汇总](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/summary.md) ·
[每次试验](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/raw.jsonl) ·
[环境](../../benchmarks/results/baseline-0.6.1-macos-arm64/tcp-echo/environment.json)

## PACE 0.5.0 · Linux x86_64

![Linux 上的 TCP 吞吐量与延迟，PACE 0.5.0](assets/readme-performance.svg)

一个服务器线程，32 条持久的回环连接，64 字节消息，每条连接同一时间只有一个请求在途；每个库 10 次轮换试验，每次
试验中每条连接计入测量的请求 60,000 个、预热请求 5,000 个，总计 5,760 万次经过校验的往返。Asio 1.34.2，libuv
1.52.1，GCC 13.3.0。Intel Core Ultra 7 270K Plus（24 个逻辑 CPU），运行在共享主机上的 WSL2 Linux，2026 年 11 月 3 日。

| 库 | 请求/秒 | 试验最小–最大 | p50 µs | p95 µs | p99 µs | 进程峰值 MiB |
|:--|--:|--:|--:|--:|--:|--:|
| PACE | 329,097 | 319,851–333,075 | 79.78 | 162.68 | 200.89 | 21.37 |
| Asio | 315,704 | 308,084–319,800 | 96.79 | 123.02 | 167.79 | 20.94 |
| libuv | 302,783 | 296,177–307,197 | 94.06 | 182.69 | 215.17 | 19.25 |

PACE 的吞吐量比 Asio 高 4.2%，比 libuv 高 8.7%，p50 分别低 17.6% 和 15.2%。Asio 的 p95 和 p99 更好，PACE 的
峰值内存最高。[每次试验、环境与命令](../../benchmarks/results/linux-release-0.5.0/tcp/report.json)

## 如何解读这些数字

- 表中数值是各次试验的中位数。延迟各列是每次试验各自百分位数的中位数，而不是把所有请求合在一起计算的百分位数。
  最小–最大是各次试验之间观察到的离散范围，不是置信区间。
- 各库的对比以同一次测量为准。每组结果均给出主机、版本及连接数。
- 每条连接只有一个在途请求的回环回显，测量的是库和内核在每个请求上的开销。它不能预测真实网络上、使用流水线或
  过载情况下的吞吐量。

## 复现

```sh
xmake f -c -m release -o build/bench --benchmarks=y --tests=n --examples=n -y
xmake -y
python3 scripts/run_benchmarks.py --executable build/bench/<plat>/<arch>/release/pace_bench --require-all \
    --repeats 5 --clients 8 --requests 5000 --warmup 500 --bytes 64 --label "<host>" --output <directory>
```

`scripts/run_baseline.py` 会把这项测量与其他所有测试套件一起运行。[基准测试方法](../../benchmarks/README.md)

## 参见

- [运行时热路径](runtime.zh.md)
- [早期的 TCP 研究](history/README.zh.md)
