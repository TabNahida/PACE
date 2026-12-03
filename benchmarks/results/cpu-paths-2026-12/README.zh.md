<!-- source-hash: 879352acf188 -->
# 2026 年 12 月 CPU 热路径

[English](README.md) · [macOS OpenSSL 原始试次](raw/macos-openssl/summary.csv) · [macOS AWS-LC 原始试次](raw/macos-aws/summary.csv)

直接父版本为 `ddb6d58fa5069424f6ea56ec0acdabbd281d2f00`。Apple arm64 主机运行 macOS 27.2.1，
使用 Apple Clang 21.0.0。Linux 性能主机是 Xeon E5-2683 v4 上有 16 个 vCPU 的 Debian 13 KVM 客机，
使用 GCC 14.2.0。两台主机均用 release 构建。macOS 选择 NEON，Linux 构建以 SSE4.2 为目标，
微基准固定在一个 vCPU 上。微基准预热后计时并校验输出。成对试次交替运行顺序，表中列出各组中位数。
原始文件保留逐次结果、单次操作耗时、校验和及二进制哈希。

## macOS arm64

| 探测 | 负载 | 父版本 | 当前版本 | 变化 |
|:--|:--|--:|--:|--:|
| 任务创建和完成，OpenSSL 构建 | 100,000 个任务 | 18.17 ns | 11.70 ns | −35.6% |
| HTTP/1 字段，AWS-LC 构建 | 2 个 | 41.61 ns | 41.14 ns | −1.1% |
| HTTP/1 字段，AWS-LC 构建 | 8 个 | 249.06 ns | 195.23 ns | −21.6% |
| HTTP/1 字段，AWS-LC 构建 | 64 个 | 2,718.27 ns | 2,132.22 ns | −21.6% |
| HPACK、QPACK Huffman，AWS-LC 构建 | 解码 97 字节 | 214.67 ns | 137.38 ns | −36.0% |
| HPACK、QPACK Huffman，AWS-LC 构建 | 统计 97 字节 | 185.35 ns | 99.31 ns | −46.4% |
| QUIC AES-128-GCM，AWS-LC | 保护并解开一个数据报 | 363.90 ns | 327.20 ns | −10.1% |
| QUIC AES-128-GCM，AWS-LC | 保护并解开三个数据报 | 718.99 ns | 632.40 ns | −12.0% |

非加密行的提供方标记用于区分构建，两种提供方共用解析器和分配器。OpenSSL 初测的 8 字段、
64 字段、97 字节 Huffman 解码和单数据报 QUIC 操作耗时分别下降 12.9%、19.6%、35.4% 和 6.5%。
OpenSSL 复测波动较大，8 字段中位数下降 18.0%，64 字段和 97 字节解码中位数与父版本的差距在 1.3% 以内。
[OpenSSL 初测](raw/macos-screening) · [OpenSSL 复测](raw/macos-openssl/summary.csv)

OpenSSL 组件套件中，未启动任务耗时从 14.52 增至 16.11 ns，context 外等待链从 65.90 增至 73.85 ns。
单独对运行中 context 内的等待链复测 12 对后，差距在 2% 以内。AWS-LC 构建的等待链降幅较大。
任务创建和完成的探测直接反映了帧池在 reactor 路径上的收益。
[父版本组件数据](raw/macos-parent-suites/components.md) · [当前组件数据](raw/macos-candidate-suites/components.md) · [复测](raw/macos-frames/summary.csv)

## Linux x86_64

| 探测 | 提供方 | 父版本 | 当前版本 | 变化 |
|:--|:--|--:|--:|--:|
| context 内四层等待链 | OpenSSL | 161.91 ns | 124.51 ns | −23.1% |
| HTTP/1 SSE4.2，2 字段 | OpenSSL | 127.20 ns | 133.32 ns | +4.8% |
| HTTP/1 SSE4.2，8 字段 | OpenSSL | 673.94 ns | 646.85 ns | −4.0% |
| HTTP/1 SSE4.2，64 字段 | OpenSSL | 8,473.43 ns | 7,530.61 ns | −11.1% |
| 解码 97 字节的 Huffman 字符串 | OpenSSL | 408.82 ns | 349.71 ns | −14.5% |
| 解码 97 字节的 Huffman 字符串 | AWS-LC | 410.13 ns | 349.36 ns | −14.8% |
| QUIC AES-128-GCM 单数据报加解密 | OpenSSL | 1,730.24 ns | 1,670.66 ns | −3.4% |
| QUIC AES-128-GCM 单数据报加解密 | AWS-LC | 1,330.09 ns | 1,163.91 ns | −12.5% |
| QUIC 大块传输有效吞吐量 | OpenSSL | 62.64 MiB/s | 67.94 MiB/s | +8.5% |

SSE4.2 行扫描阈值提高到 32 字节后复测七对。2 字段的扫描仍慢 4.8%，8 和 64 字段耗时下降。
[SSE4.2 最终试次](raw/linux-sse-tuned/summary.csv)

QUIC 的 64 字节回环往返中位数从 45.98 µs 变为 47.10 µs，三次试验的范围有重叠。
OpenSSL 的 X25519 恢复速率提升 2.9%–3.0%，混合组提升 0.2%–1.8%。AWS-LC 恢复速率变化为
−0.6% 至 +1.6%。Linux TLS 大块传输的中位数与父版本相差 1.2% 以内。
[Linux OpenSSL 试次](raw/linux-openssl/summary.csv) · [Linux AWS-LC 试次](raw/linux-aws/summary.csv)

## TLS 握手与大块传输

每组握手验证 200 个连续的回环连接，检查对端验证和恢复状态。大块传输在握手完成后开始计时，总量为 32 MiB，
每次写入 16 KiB。对照程序取自 `86b4a7a`，使用同一 OpenSSL 3.5.7 包中的 libssl。
[历史探测和证书准备](../tcp-tls-2026-12-02/README.zh.md)

| macOS OpenSSL 初测，恢复握手/秒 | 父版本 | 当前版本 | libssl | 当前版本相对 libssl |
|:--|--:|--:|--:|--:|
| ECDSA P-256 / X25519 | 5,531 | 5,755 | 5,699 | +1.0% |
| ECDSA P-256 / X25519MLKEM768 | 4,383 | 4,489 | 4,490 | −0.02% |
| RSA 2048 / X25519 | 5,554 | 5,738 | 5,737 | +0.02% |
| RSA 2048 / X25519MLKEM768 | 4,363 | 4,479 | 4,639 | −3.4% |

初测相对父版本上升 2.4%–4.0%，复测为 −1.7% 至 +3.2%。复测两套实现的最小值和最大值相差较大，
该轮无法确认剩余差距。最后五对 macOS TLS 试次中，恢复速率比 libssl 低 0.9%–3.2%，
相对父版本变化为 −2.7% 至 +0.8%。AWS-LC 的恢复速率上升 1.3%–4.1%。原始数据包含大块传输及逐记录的加解密速度。
父版本已按密钥复用 AEAD 上下文，TLS 记录也已各使用一个缓冲区。本次改动优化密钥派生，在栈上构造
TLS 1.3 标签，并用当前提供方的一次 HMAC 处理单块 HKDF 扩展。
[OpenSSL 初测](raw/macos-screening) · [OpenSSL 复测](raw/macos-openssl/summary.csv) · [AWS-LC 复测](raw/macos-aws/summary.csv) · [OpenSSL 最后一轮](raw/macos-openssl-final/summary.csv)

QUIC 接收在同一分配中存放包头和密文，普通发送路径在预留的输出缓冲区里组包并加密。
qlog 跟踪会复制明文，捎带的 ACK 可能有独立的帧缓冲区。微基准计时独立的 UDP 数据报，
其中一组在同一密钥下依次处理三个数据报。

## TLS 接收暂存实验

原型将任务帧池的单帧上限从 4 KiB 提至 32 KiB，总预算仍为 128 KiB。这样可复用带 16 KiB 密文暂存区的
TLS 接收协程帧，也可复用其他带较大 socket 暂存区的帧。macOS 上用 OpenSSL 交替进行五对试次。
AES-GCM 大块传输中位数为 1,402 和 1,522 MiB/s，试次范围重叠。ChaCha20-Poly1305 从 775 降至
731 MiB/s，恢复握手中位数也下降。因此保留原先的 4 KiB 单帧上限。

复现时只将 `src/runtime/io_context.cpp` 的 `largest_frame` 改为 32768，重编 `pace_tls_bench`，
使用相同证书交替运行两版程序。
[暂存实验试次](raw/macos-large-frame)

## 头部字段存储实验

四字段内联原型已撤回。独立探测程序使用父版本的 HTTP/1 字段解析器，分别测试 2、8 和 64 个字段。
分配次数取自单次独立解析，计时另行运行。

| 字段数 | 分配次数，父版本 → 原型 | 父版本 | 原型 |
|--:|:--|--:|--:|
| 2 | 1 → 0 | 42.80 ns | 29.82 ns |
| 8 | 3 → 3 | 228.03 ns | 230.58 ns |
| 64 | 59 → 59 | 2,588.99 ns | 2,611.28 ns |

macOS arm64 上每个 map 从 64 增至 240 字节。最小样例少分配一次，典型样例仍需分配底层 vector 和较长的字段值。
Instruments 在 Mac 沙箱内无法建立缓存，Linux 主机也没有 `perf`。
[计数和计时探测](header-storage/probe.cpp) · [原型补丁](header-storage/four-inline-fields.patch)

## HTTP/1 缓冲头部拷贝

另一个分配计数实验将父版本的 HTTP/1 接收方式与通过视图解析同一段数据比较。2、8 和 64 字段的普通分配次数
从 2、4、60 降至 1、3、59。macOS 上五对试次的中位数从 61.67 降至 44.59 ns、263.27 降至 243.56 ns、
2,858.78 降至 2,762.45 ns。探测将头部拷贝和字段解析从 socket I/O 中分离。当前版本仍让请求和响应各自拥有
解析出的字段，解析后再从接收缓冲区消费头部。

对头部字段存储探测的副本应用[探测补丁](head-copy/borrowed-head-probe.patch)，用父版本的头文件编译。
带 `copy` 参数运行父版本模式，不带参数运行视图模式。[原始试次](head-copy)

## CPU 工作窃取

四个工作线程计算 4,096 个请求体的 SHA-256，输入为 4 KiB 或 64 KiB。两组的大输入都占四分之一。
均匀组把大输入分散到各分区，倾斜组把大输入集中在一个分区。工作线程每次领取八个任务。
静态分配和窃取的校验和一致。每次计时覆盖整批任务，线程在计时前创建。

| macOS，OpenSSL，六次试验中位数 | 静态分配 | 窃取 |
|:--|--:|--:|
| 均匀 | 9.30 ms | 8.54 ms |
| 倾斜 | 21.53 ms | 8.50 ms |

| Linux，AWS-LC，六次试验中位数 | 静态分配 | 窃取 |
|:--|--:|--:|
| 均匀 | 68.45 ms | 68.44 ms |
| 倾斜 | 203.96 ms | 68.25 ms |

可行的卸载接口只传递带自有输入的 CPU 函数，然后将结果投递回最初的 context。协程、socket、截止时间和取消状态
仍留在原 context。原型测量哈希批次及负载倾斜的影响。线上服务的端到端比较还需测量传递、取消和 reactor 唤醒开销。
运行时调度策略保持现状。
[原型](../../cpu_stealing.cpp) · [Mac 试次](raw/stealing-macos.csv) · [Linux 试次](raw/stealing-linux.csv)

## 现有套件

基线脚本测量运行时热路径、网络热路径、组件、路由、网关组件、HTTP close、协议多路复用、WebSocket 和 QUIC 传输。
仓库中的 QUIC 传输探测仅在 Linux 构建。两台主机均完成了 OpenSSL 的适用计时套件。
[macOS 父版本](raw/macos-parent-suites/README.md) · [macOS 当前版本](raw/macos-candidate-suites/README.md)

[Linux 父版本](raw/linux-parent-suites/README.md) · [Linux 当前版本](raw/linux-candidate-suites/README.md)

## 验证

macOS 全协议构建启用语料回放，OpenSSL 通过 67 项，AWS-LC 通过 66 项。ASan/UBSan 覆盖 runtime、
HTTP/1、HTTP/2、HTTP/3、TLS 和 QUIC。逐个运行 HTTP/1 请求及响应、HPACK、QPACK、TLS 记录及 QUIC wire
模糊测试目标。Huffman 解码器与父版本的 755,360 次差分结果一致。MinGW i386 和 x86_64 交叉构建使用
`libssl_test_peers=n`。

Linux OpenSSL 全协议测试中 24 个套件通过 17 个。直接客户端、HTTP/1、网关、原生 TLS、网络、代理和统一客户端
的失败用例在父版本以相同数量复现。当前版本的 SSE4.2 与标量差分测试通过 24,721 条断言。

## 复现

按[英文复现步骤](README.md#reproduce)构建两侧相同的提供方和编译参数，将探测代码复制到父版本，
并应用仅调整字段解析函数链接方式的补丁。Linux 用 `nas.sh build` 构建并为两侧添加 `--uring=y --cxflags=-msse4.2`，
用 `nas.sh bench` 测量。使用 `scripts/run_cpu_hotpaths.py` 保存成对试次和哈希，用
`scripts/run_baseline.py` 跑现有套件。字段存储探测先编译原始头文件，再用原型补丁重编，交替运行八对。
探测统计普通 C++ 分配，提供方和 C 分配器内部的分配不计入。
