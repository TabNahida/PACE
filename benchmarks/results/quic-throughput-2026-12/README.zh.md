<!-- source-hash: 8a29a8b684be -->
# 2026 年 12 月原生 QUIC 吞吐量与 HTTP 网关

[English](README.md)

发布版基线为使用 ngtcp2 1.26.0 的 PACE v0.6.1（`3ea97405948ed3e52a9c7a80cb3dc2eb6c3f027d`）。
原先的原生 QUIC 对比测量了 `9acc2e27ffb67687bd04ff2fc2e5d9846199393b` 和采用发送批次的
`e61883658297430b2d0f67084ec742e562787087`。发送路径修正的复测结果另列于下文。
两台主机分别是 Debian 13 KVM（16 个 Xeon E5-2683 v4 vCPU，31 GiB 内存，GCC 14.2，Linux 7.3.4）
和 Apple M6 arm64 Mac（Apple Clang 21）。两台主机的 QUIC 对比均使用 OpenSSL release 构建。
[Linux 二进制及工具版本](raw/linux/builds.txt) · [macOS 二进制哈希](raw/macos/binaries.sha256)

## QUIC 传输

两个 IPv4 回环对端在同一个线程上共享一个反应器。吞吐量测试先用 1 MiB 预热，再以 16 KiB 为单位传输
32 MiB，两段数据均校验。计时包含发送端等待接收端确认。延迟测试预热 32 次，随后测量 1,024 次往返，
每次发送 64 字节请求并接收一字节响应。下表为九次交替试验的中位数与最小–最大值。
[Linux 试次](raw/linux/trials.jsonl) · [macOS 试次](raw/macos/trials.jsonl)

| 主机与引擎 | 吞吐量 MiB/s（最小–最大） | RTT p50 µs（最小–最大） | RTT p99 µs（最小–最大） |
|:--|--:|--:|--:|
| Linux epoll，0.6.1 | 120.4（108.8–124.2） | 50.7（48.1–53.4） | 116.5（92.1–126.8） |
| Linux epoll，父版本，逐数据报 | 64.0（55.5–67.5） | 50.2（46.7–52.6） | 84.4（67.7–101.2） |
| Linux epoll，候选版本，逐数据报 | 100.9（97.0–105.7） | 50.1（46.8–53.6） | 77.0（71.6–107.8） |
| Linux epoll，父版本，UDP 卸载 | 68.1（63.9–70.7） | 52.9（48.3–54.6） | 88.2（81.2–98.7） |
| Linux epoll，候选版本，UDP 卸载 | 125.0（114.9–128.1） | 51.8（49.1–57.2） | 86.2（74.9–110.3） |
| macOS，0.6.1 | 217.9（209.3–219.6） | 52.5（52.4–53.8） | 76.9（74.2–80.1） |
| macOS，原生父版本 | 131.8（123.4–136.0） | 61.3（61.3–61.4） | 74.6（68.3–294.3） |
| macOS，原生候选版本 | 237.0（234.1–239.9） | 61.3（61.3–62.7） | 74.7（70.6–76.0） |

Linux 默认使用 epoll，并在系统支持时启用 UDP 批处理和 GSO/GRO。吞吐量提高 84%，达到 0.6.1 同一轮的
120.4 MiB/s 及存档中的 121.5 MiB/s。强制逐数据报收发时吞吐量提高 58%，比同轮的 0.6.1 低 16%。
macOS 上吞吐量提高 80%，比 0.6.1 高 9%。Mac 上原生实现的 64 字节请求 p50 仍比 0.6.1 高约 9 µs。
[存档的 Linux I/O 对比](../linux-io-2026-12/README.md)

Linux 另做了 25 次延迟试验，对比父版本和仅为排队的数据包批次使用新节奏的原型。逐数据报的 p99 中位数
分别为 84.9 和 85.6 µs，启用卸载时分别为 90.1 和 90.8 µs，试次范围均有重叠。最终代码的九次复测
在两种模式下的 p99 中位数都低于父版本。若将新计费方式也用于单个数据包，同一轮 25 次试验的逐数据报和
卸载 p99 分别是 90.3 和 98.0 µs。最终代码为单个排队帧沿用原有节奏计算。
[延迟筛选试次](raw/linux/scoped-latency.jsonl)

## 发送节奏复核

曾有三轮修改将记账移到交给套接字时。连续复核发现写入重试、包号历史和路径退役仍引入新的缺陷，因而放弃该方案。
本次从 `e618836` 开始，沿用异步写入器，限制每条路径等待 UDP 发送的已保护 1-RTT 数据，检查最终包长，
并在确认本地拒绝后释放恢复额度。

使用同样的大块传输和 64 字节延迟负载，重新构建三组 OpenSSL release 二进制并交替测量九轮。
吞吐量门槛按相对 `e618836` 的每轮吞吐量比值的中位数判断。Linux UDP 卸载的吞吐量中位数还须达到同轮
v0.6.1 的中位数。

| 主机与版本 | 吞吐量 MiB/s（最小–最大） | RTT p50 µs（最小–最大） | RTT p99 µs（最小–最大） |
|:--|--:|--:|--:|
| Linux epoll，v0.6.1 | 114.4（110.0–119.4） | 51.0（49.4–59.0） | 115.2（107.3–125.1） |
| Linux 逐数据报，e618836 | 97.7（94.9–99.4） | 52.8（47.0–54.0） | 92.5（86.8–105.4） |
| Linux 逐数据报，本次 | 101.7（88.0–106.5） | 41.0（38.5–45.6） | 83.5（79.0–97.7） |
| Linux 卸载，e618836 | 119.0（114.5–123.8） | 55.1（49.3–57.1） | 100.1（88.5–109.3） |
| Linux 卸载，本次 | 129.8（117.1–142.1） | 45.6（42.9–50.0） | 97.0（84.7–102.8） |
| macOS，v0.6.1 | 216.9（209.7–217.9） | 52.1（51.8–53.4） | 76.0（68.0–82.8） |
| macOS，e618836 | 238.7（229.9–241.5） | 61.3（61.3–62.7） | 74.7（73.3–112.0） |
| macOS，本次 | 229.7（216.4–234.5） | 61.3（61.3–62.7） | 82.8（73.3–108.0） |

逐数据报、卸载和 macOS 的成对吞吐量比值中位数分别为 1.041、1.078 和 0.962，均达到 0.95。
Linux 卸载吞吐量中位数为 129.8 MiB/s，高于发布版的 114.4 MiB/s。macOS p99 从 74.7 增至 82.8 µs。
[Linux 原始试次](raw/paced-send/linux.jsonl) · [macOS 原始试次](raw/paced-send/macos.jsonl) · [Linux 构建信息](raw/paced-send/linux-builds.txt) · [macOS 构建信息](raw/paced-send/macos-builds.txt)

## 与 `3043b20` 对比发送路径评审修复

本次修复沿用入队时记账，每个 UDP 绑定有独立写入器。丢包恢复保留尚未入队的探测包，原生 UDP 在提交数据报前
复查拥塞窗口。复测沿用上文的 OpenSSL release 构建和测试负载，每对试次交替运行两个版本。变化列按每轮
比值取中位数。表中的 Linux 试次用 `taskset -c 4` 将两个版本都绑到 CPU 4，macOS 使用默认调度。

| 模式，各 21 对 | 吞吐量 MiB/s，基线 → 本次 | 成对吞吐量变化 | RTT p50 µs，基线 → 本次 | 成对 p50 变化 | RTT p99 µs，基线 → 本次 | 成对 p99 变化 |
|:--|--:|--:|--:|--:|--:|--:|
| Linux epoll 逐数据报 | 104.66 → 104.01 | +0.48% | 41.98 → 42.54 | −0.06% | 78.92 → 82.69 | +0.07% |
| Linux epoll 卸载 | 136.31 → 137.39 | −1.48% | 46.63 → 46.53 | +2.47% | 84.66 → 84.13 | +0.45% |
| macOS arm64 | 219.02 → 219.37 | −0.16% | 61.33 → 61.33 | 0.00% | 84.71 → 86.63 | +2.60% |

三种模式的吞吐量和两个 RTT 分位数均达到成对 3% 门槛。Linux 卸载达到 137.39 MiB/s，高于同轮
v0.6.1 的 118.65 MiB/s。
[Linux 试次](raw/review-fixes/linux-pinned.jsonl) · [macOS 试次](raw/review-fixes/macos.jsonl) ·
[构建哈希](raw/review-fixes/builds.txt)

优化探测状态分配前，Linux 未绑核的 21 对试次达到吞吐量门槛，逐包 p99 增加 3.42%，卸载 p50／p99
分别增加 3.86%／3.21%。第一次绑核试次中，逐包 p99 仍增加 3.07%。随后改为仅在需要时分配延后的 PTO
状态，普通发送跳过探测处理。优化后首次 macOS 测量遇到较高的主机负载，基线降至 142.75 MiB/s，
成对吞吐量变化为 −6.51%。表中采用本地构建与测试作业结束后复测的数据。
[早期 Linux 未绑核试次](raw/review-fixes/linux-unpinned.jsonl) ·
[早期 Linux 绑核试次](raw/review-fixes/linux-before-tuning-pinned.jsonl) ·
[早期 macOS 试次](raw/review-fixes/macos-before-tuning.jsonl) ·
[macOS 高负载试次](raw/review-fixes/macos-loaded.jsonl)

## Linux 性能剖析与包计数

`perf stat` 统计两个对端、初始化、预热以及传输的成本。下表的 CPU 数据把五次试验中的每次都按 33 MiB
应用数据归一化。调用次数来自单独的 [libc 插桩](linux_calls.c) 运行，包含两个方向尝试的 UDP 和 epoll 调用，
也计入返回 would-block 的调用。报文长度直方图将 GSO 分段还原后统计实际发送的 UDP 载荷。主机的 tracefs
权限限制了 `perf trace`。[计数器试次](raw/perf/stat-trials.jsonl) · [报文长度直方图](raw/perf)

| Linux epoll 版本 | CPU ms/MiB | 周期/字节 | 指令/字节 | 计数的调用/MiB | epoll 等待/MiB | UDP 包/MiB | 最常见 UDP 载荷 |
|:--|--:|--:|--:|--:|--:|--:|--:|
| 0.6.1 | 8.95 | 24.23 | 32.55 | 2,027 | 35 | 941 | 1,200 B |
| 父版本，逐数据报 | 17.00 | 46.44 | 50.15 | 2,712 | 388 | 967 | 1,447 B |
| 父版本，卸载 | 17.25 | 45.99 | 45.58 | 2,381 | 388 | 971 | 1,447 B |
| 候选版本，逐数据报 | 11.30 | 30.25 | 42.29 | 1,696 | 51 | 797 | 1,447 B |
| 候选版本，卸载 | 9.08 | 24.62 | 36.47 | 496 | 51 | 801 | 1,447 B |

父版本使用约 91% 的单核 CPU，0.6.1 使用约 99%。父版本的 STREAM 数据报更大，每次传输同时会发出约
6,400 个应用层纯 ACK 包。0.6.1 的 ngtcp2 适配层将发送报文限制在 1,200 字节，并关闭 PMTU 探测。
原生实现的 IPv4 探测上限是 1,472 字节，构包还为数据包头和帧头预留空间。

下表来自带符号的 `releasedbg` 构建，使用 `perf record -g`，按样本周期数加权。
[分类脚本](profile_stages.py)依据最近的已识别栈帧为样本归类，内联和栈展开会影响估值。
剩余周期分布在负载校验、初始化及无法归类的内核或用户态工作中。
[原始调用栈](raw/perf) · [各阶段计数](raw/perf/stages.csv)

| 操作 | 0.6.1 | 父版本逐数据报 | 候选版本逐数据报 | 候选版本卸载 |
|:--|--:|--:|--:|--:|
| UDP 系统调用 | 34.5% | 25.7% | 26.4% | 21.0% |
| UDP 用户态 | 0.4% | 10.4% | 9.5% | 7.9% |
| 密码学操作（含固定比特 GREASE） | 22.9% | 24.3% | 26.0% | 30.7% |
| 数据包构建及解析 | 12.9% | 11.6% | 9.9% | 13.6% |
| ACK 与丢包处理 | 4.8% | 2.0% | 2.2% | 1.5% |
| 拥塞与发送节奏控制 | <0.1% | 0.2% | <0.1% | 0.3% |
| 流与流量控制 | 4.0% | 3.2% | 2.6% | 3.4% |
| 定时器与反应器 | 2.0% | 5.9% | 3.9% | 4.2% |

原发送节奏使反应器频繁处理很小的发送批次。计数构建中，约有 25,300 次应用数据发送尝试受发送节奏限制，
受拥塞窗口限制的次数为零。原生拥塞窗口最大观测值为 35.7 MB，在途数据不到 17 KiB。拥塞控制本身只占少量
周期。候选版本对排队批次用同一个时间点检查是否具备发送资格及扣减额度，保护前面数据包的耗时不会消耗该批次的
额度。额度以初始拥塞窗口为上限，受节奏控制的发送仍须检查当前拥塞窗口，丢包恢复继续记录各包自己的发送时间。
批次变大后，反应器轮次和 ACK 减少，GSO/GRO 可以进一步摊薄系统调用成本。候选版本强制逐数据报收发时，
每字节周期数仍比 0.6.1 多 25%。系统调用次数下降，UDP 用户态处理和包保护仍比 0.6.1 占用更多采样周期。
[诊断计数](raw/diagnostics) · [QUIC 发送节奏规范](https://www.rfc-editor.org/rfc/rfc9002.html#section-7.7)

两个版本都以 256 KiB 流窗口、4 MiB 连接窗口和 CUBIC 起步。原生 PACE 每消费半个接收窗口便发放新额度，
若两次更新相隔不到两个 RTT，可将窗口翻倍，流窗口和连接窗口分别以 1 MiB 和 16 MiB 为上限。0.6.1
适配层沿用 ngtcp2 关闭接收窗口自动调节的默认设置，在读取时增加可通告的额度，ngtcp2 在新增额度超过
四分之一窗口时发送 `MAX_DATA` 或 `MAX_STREAM_DATA`。原生父版本每次传输约有 250 次等待流额度，
没有等待连接额度，约有 12,400 次因本地流发送缓冲区已满而等待。将两个初始窗口及相应缓冲上限扩大到
四倍的原型在七次成对试验中使吞吐量从 64.0 降至 56.5 MiB/s。最终窗口仍为 256 KiB 和 4 MiB。
[窗口试次](raw/linux/windows.jsonl) · [ngtcp2 额度规则](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_conn.c#L3051)

两个版本的 ACK 阈值均为两个可引发 ACK 的数据包。原生父版本允许按序单包等待最多 25 ms，ngtcp2
使用不超过平滑 RTT 八分之一的延迟，且不超过已通告上限。计数运行中，原生的纯 ACK 包没有因单包的
ACK 定时器到期而发出。每 MiB 的 ACK 数量主要随发送批次和反应器调度变化。
[ngtcp2 默认值](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_settings.c#L29) · [ngtcp2 ACK 延迟](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_conn.c#L1752)

仅增加空闲期间积累的额度时，Linux 卸载模式的吞吐量仍在 67 MiB/s 左右，逐数据报模式从 65.2 降至
60.5 MiB/s。对一批包使用同一时间点计算及扣减额度后才测到收益。Mac 上降低 RTT 下限和减少分配的试验与父版本
的范围重叠，均未保留。[Linux 仅调整额度试次](raw/linux/pacing-credit-trials.jsonl) · [Mac 筛选试次](raw/macos)

## HTTP 网关

基准运行器的完整矩阵通过全部 120 次试验，校验了 1,920 万个计时响应。每个情形使用 32 条持久连接和
4 KiB 响应体，每条连接预热 200 次并计时 5,000 次。测试在四种负载及一个或四个工作线程下轮换
epoll、io_uring 和 nginx。代理情形使用两个相同的 PACE 源站，每个源站使用 epoll 和两个工作线程。
被测分支已包含 `235b162` 对 GCC 下 HTTP/1 请求头处理的修复，网关和源站均通过预热。网关测试现在也
可以从没有 Git 元数据的源码归档中运行。[完整矩阵及构建清单](raw/gateway)

| 无缓存反向代理 | PACE epoll 请求/秒 | PACE io_uring 请求/秒 | nginx 1.26.3 请求/秒 |
|:--|--:|--:|--:|
| 1 个工作线程 | 15,059（14,623–16,442） | 22,718（21,347–23,162） | 31,757（30,276–32,381） |
| 4 个工作线程 | 49,336（40,022–54,685） | 53,675（52,297–64,989） | 91,477（61,833–94,558） |

第二轮用相同的当前 PACE 源站和负载生成器，成对比较当前 epoll 网关、从标签重建的 0.6.1 epoll 网关
和 nginx。单工作线程时，两个 PACE 版本分别为 15,390 和 19,661 请求/秒；四工作线程分别为
45,513 和 73,635。当前 PACE 前端每个已校验请求多耗约 28% CPU，单工作线程为 64.9 和 50.8 µs，
四工作线程为 61.4 和 48.0 µs。固定源站后的复测将额外耗时定位到网关前端，尚未细分到具体 HTTP 函数。
[成对代理试次](raw/gateway/paired-proxy.json)

## 复现方法

复跑本次复核时，按以下配置构建 v0.6.1 源码归档、`e618836` 和本次源码。在交替试次脚本中将
`e618836` 作为父版本，本次源码作为候选版本。macOS 传入三组源码目录和二进制路径，省略模式参数。
可用 `--workload bulk` 与 `--workload latency` 分别运行交替试次。

构建 v0.6.1 源码归档、原生父版本和候选版本。均使用 release 和
`--tls=y --dns=y --quic=y --http2=y --http3=y --protocol_benchmarks=y`，Linux 另启用 `--uring=y`。
发布标签需加 `--quic_backend=ngtcp2`。[macOS 适配补丁](macos-v0.6.1.patch)在 Mac 上启用旧探针
并修改 RSS 读取方法；原生父版本也应用同样的探针移植改动。Linux 上用 `nas.sh build` 构建，
用 `nas.sh bench` 测量。

给[交替运行脚本](compare.py)传入各版本的源码目录与二进制路径。Linux 设 `PACE_IO_BACKEND=epoll`，
标签版本用 `single`，两个原生版本各跑 `single` 和 `offload`，macOS 可省略最后一列。
从源码目录运行下列命令以采集更多 Linux 诊断数据。性能剖析探针用 `releasedbg` 构建以保留符号。
[诊断计数脚本](diagnose.py)及[扩大窗口补丁](larger-windows.patch)分别应用到原生父版本的不同副本。

```sh
PACE_IO_BACKEND=epoll python3 "$report/compare.py" --repeats 9 \
    "release,$release_source,$release_bin,single" "parent,$parent_source,$parent_bin,single" \
    "candidate,$candidate_source,$candidate_bin,single" "parent-offload,$parent_source,$parent_bin,offload" \
    "candidate-offload,$candidate_source,$candidate_bin,offload"
cc -shared -fPIC -O2 -o build/linux_calls.so "$report/linux_calls.c" -ldl
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single LD_PRELOAD="$PWD/build/linux_calls.so" "$bin" bulk
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single perf stat -x, \
    -e task-clock,cycles,instructions,context-switches,cpu-migrations,page-faults -- "$bin" bulk
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single perf record -F 1999 -g --call-graph dwarf,4096 \
    -o build/quic.data -- "$symbolized_bin" bulk
perf script -F period,ip,sym,dso -i build/quic.data > build/quic.samples
python3 "$report/profile_stages.py" build/quic.samples
TMPDIR="$PWD/build/tmp" python3 scripts/run_baseline.py --source . --build-dir build/release \
    --output build/gateway --label "Debian 13 KVM, GCC 14, native PACE" --suites http_gateway
```

先创建临时目录，再运行网关测试。成对的补充测量用 `scripts/run_gateway_benchmarks.py`，
沿用当前网关和负载生成器，用 `--baseline` 指定重建的 0.6.1 网关，并设置
`--scenarios proxy --workers 1,4 --backends epoll,baseline,nginx`。

## 验证

全协议 `xmake test -P . -j 1 -v` 在 Linux epoll 和 io_uring 上均通过 38/38 个目标，
macOS OpenSSL 通过 37/37，AWS-LC 通过 36/36。每个配置各运行 20 轮 QUIC 和 HTTP/3 套件，
包括 QUIC 丢包恢复和流量控制用例。MinGW i386 和 x86_64 全协议构建均编译和链接通过。

Linux curl 对端通过了包括 HTTP/3 在内的互通用例，OpenSSL 对端通过 TLS 1.2 和 TLS 1.3。
重建的 ngtcp2 对端与原生实现双向交换并校验测试数据，其测试工具适配了
[当前的回执协议](adapt-release-interop.py)。两台主机均未安装 h3spec。clang-format 22、
改动行 clang-tidy 22、52 个 Python 运行器测试、双语文档与模块生成检查均通过。
[测试结果](raw/verification.json)
