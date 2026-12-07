<!-- source-hash: e882dd1d0a47 -->
# TCP 回显

[English](tcp.md) · [性能](README.zh.md)

## 2026 年 12 月 · Linux epoll 与 macOS

### Linux x86-64 · epoll

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/readme/tcp-echo-dark.svg">
  <img src="../assets/readme/tcp-echo-light.svg" alt="PACE bb662d2a 在 Linux epoll 上与 Asio、libuv、Tokio 和 Go 的 TCP 回显吞吐量及 p50、p99 延迟" width="100%">
</picture>

12 月 7 日，PACE `bb662d2a` 在 Debian 13 的 Xeon E5-2683 v4 虚拟机上与独立版 Asio 1.34.2、libuv 1.52.1、Tokio 1.54.1 和 Go 1.24.4 轮换测量。服务端绑定一个 CPU，八条持久连接传输 64 字节消息，每条连接每次只有一个在途请求。每条连接由独立的 C++ 阻塞客户端线程驱动，预热 500 次，再测量 5,000 次往返，逐字节核对含连接标识和消息序号的回显。

| 实现 | 轮数 | 往返/秒 | p50 (µs) | p99 (µs) |
| :-- | --: | --: | --: | --: |
| PACE | 9 | **109,550** [106,818–110,626] | 71.86 [71.42–74.03] | **86.10** [83.28–97.77] |
| Asio | 9 | 103,792 [98,069–104,671] | 75.85 [75.44–80.60] | 92.78 [88.36–133.58] |
| libuv | 9 | 92,067 [88,339–93,908] | **70.07** [61.77–70.78] | 146.80 [139.10–150.77] |
| Tokio | 9 | 107,577 [104,705–110,582] | 72.80 [71.25–75.36] | 87.28 [83.49–99.36] |
| Go | 9 | 86,735 [81,995–88,447] | 78.11 [77.34–78.91] | 152.21 [151.40–160.76] |

表中给出中位数及 [最小值–最大值]。延迟为各轮百分位数的中位数。[Linux 逐轮记录](../../benchmarks/results/external-peers-2026-12/raw/tcp/trials.jsonl)

### macOS arm64

12 月 6 日在 Apple M6 上测量了 PACE `8dcf70cc`、Asio 和 libuv，连接数、消息大小、预热及测量次数与上述 Linux 用例相同，每种实现各五轮。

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
