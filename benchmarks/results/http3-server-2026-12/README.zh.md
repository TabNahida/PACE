<!-- source-hash: 1f2b8738de6e -->
# HTTP/3 服务端吞吐量，2026 年 12 月

[English](README.md) · [性能报告](../../../docs/performance/comparisons.zh.md)

## 工作负载和构建

12 月外部对比中，原生 PACE、nginx 和 H2O 的吞吐量分别为 2.13 万、6.02 万和 6.60 万请求/秒。
本次在同一台 Debian 13 x86-64 NAS 上复跑 4 KiB 用例。处理器为 Intel Xeon E5-2683 v4，
走 IPv4 回环，服务端与压测端绑定在互不重叠的 CPU 集。服务端只有一个工作线程，绑定 CPU 4。
四个客户端线程运行在 CPU 8–15 上，共用八条连接，每条连接有八个请求循环。每次试验前，
curl 连续三次校验协议和完整响应。所有服务端共用同一个 PACE 压测端，校验每份响应的状态码、
长度和所有正文字节。计时窗口为两秒，包含客户端和连接启动。每轮轮换实现顺序，结果取中位数和
实测范围。[原始工作负载](../external-2026-12/README.zh.md)

| 实现 | 构建 |
|:--|:--|
| PACE 父版本和压测端 | `a9e62f36ec62c3f83cb678b495a30036c281e1f4`，GCC 14，xmake `releasedbg`，epoll，OpenSSL 3.5.7 密码学库 |
| PACE v0.6.1 | 标签 `3ea97405948ed3e52a9c7a80cb3dc2eb6c3f027d`，使用相同编译器、构建模式和 I/O 后端，依赖 nghttp3 1.18.0、ngtcp2 1.26.0 和 OpenSSL 3.5.7 |
| nginx | 系统 nginx 1.26.3（Debian `1.26.3-3+deb13u12`），运行时使用 OpenSSL 3.5.9 |

两个 PACE 服务端的处理函数以相同方式构造 4 KiB 缓冲响应。nginx 沿用原配置，开启 `quic_gso on`，
提供预热的静态文件。压测端使用 TLS 1.3、X25519 和 AES-128-GCM。各服务端共用同一个 P-256
测试证书。每个试验目录包含二进制哈希、CPU 集、命令及工具版本。

## 发布版对比

| 服务端 | 请求/秒，中位数［范围］ | p50 (µs) | p99 (µs) | 服务端 CPU (µs/请求) |
|:--|--:|--:|--:|--:|
| PACE 父版本 | 22,531［22,325–22,984］ | 2,791 | 3,427 | 44.21 |
| PACE v0.6.1 | 22,413［21,483–23,730］ | 2,858 | 3,388 | 44.39 |
| nginx | 59,352［56,784–62,623］ | 1,054 | 1,470 | 16.68 |

九轮轮换中，发布版与父版本的吞吐量配对比值中位数为 1.004，未测到原生父版本相对 v0.6.1 的退化。
另做三轮 `perf stat`，每请求消耗的周期中位数分别为原生父版本 10.65 万、v0.6.1 11.07 万、
nginx 4.06 万。吞吐量的配对中位数显示 nginx 为父版本的 2.61 倍。
[原始试次](raw/baseline/trials.jsonl) · [Perf stat](raw/stat-per-request.csv)

## CPU 开销

对每个服务端分别施加四秒负载，使用 `perf record -g` 以 997 Hz 对 CPU 周期采样。
nginx 附加到工作进程，两个 PACE 实现附加到主线程。下表按采样周期占比拆分实测的每请求
服务端 CPU 时间。分类依据调用栈中最近且可识别的函数。分配单列统计，即使由组包器或解析器触发。
部分内核调用栈缺少触发它的系统调用，nginx 和共享库中也有裁去的符号。CSV 保留各阶段的样本数、
周期占比和未归类的开销。

| 阶段（估算，µs/请求） | PACE 父版本 | v0.6.1 | nginx |
|:--|--:|--:|--:|
| UDP 接收，内核与用户态 | 1.20 | 0.37 | 0.72 |
| UDP 发送，内核与用户态 | 15.72 | 15.43 | 2.96 |
| QUIC 包保护，接收 / 发送 | 0.45 / 3.82 | 0.36 / 4.14 | 0.37 / 2.28 |
| QUIC 接收及帧处理 | 0.49 | 1.00 | 0.01 |
| ACK 生成与区间记录 | 0.09 | 0.18 | 0.02 |
| 对端 ACK 及丢包恢复 | 0.98 | 1.34 | 0.28 |
| 流及流量控制 | 3.87 | 2.63 | 0.95 |
| QUIC 组包和写入 | 5.58 | 4.53 | 1.41 |
| HTTP/3 分帧 | 6.05 | 4.07 | 0.75 |
| QPACK | 1.24 | 1.05 | 1.08 |
| 请求路由和处理函数 | 1.85 | 0.81 | 3.39 |
| 分配 | 2.10 | 1.31 | 0.47 |
| 协程和事件调度 | 1.33 | 1.29 | 1.32 |

PACE 的 UDP 发送、QUIC 组包及写入、发包保护共占采样周期的 52.5%，其中仅内核 UDP 发送就占 31.1%。
相对 v0.6.1，原生 HTTP/3 和流的记账开销更高，但整体 CPU 开销接近。QPACK 占原生 PACE 采样周期约
2.6%，每请求约 1.24 µs，nginx 为 1.08 µs。
[分阶段 CSV](raw/stage-cpu.csv) · [调用栈和自身采样](raw/profiles/)

NAS 无权访问系统调用跟踪点。单独试验拦截 libc 的 UDP 和 epoll 调用，计入返回 `EAGAIN` 的尝试。
按辅助数据中的 `UDP_SEGMENT` 和 `UDP_GRO` 展开成功收发的数据报。稳定运行时，QUIC 短包头
的包占据一个 UDP 数据报的剩余部分。启动阶段，一个数据报也可能包含多个长包头的包。
这些试验仅在服务端启用插桩。[UDP 调用计数](raw/udp-per-request.csv)

| 服务端 | 接收调用/请求 | 接收数据报/请求 | 发送调用/请求 | 发送数据报/请求 | 通过 GSO 发送的数据报 | 最长发送 UDP 负载 |
|:--|--:|--:|--:|--:|--:|--:|
| PACE 父版本 | 0.276 | 0.777 | 0.635 | 4.135 | 13.5% | 1,472 B |
| v0.6.1 | 0.647 | 0.616 | 4.248 | 4.248 | 0% | 1,200 B |
| nginx | 0.252 | 0.252 | 0.252 | 0.399 | 40.0% | 65,500 B |
| nginx，1,472 字节上限 | 0.252 | 0.252 | 0.250 | 3.145 | 96.0% | 1,472 B |

父版本主要使用 `sendmmsg` 和 `recvmmsg`，v0.6.1 使用 `sendto` 和 `recvfrom`，
nginx 使用 `sendmsg` 和 `recvmsg`。插桩期间，各服务端均未收到经 GRO 合并的数据报。

另一份客户端构建通告 1,472 字节的 UDP 负载上限，与原生服务端在该 IPv4 路径的上限一致。
nginx 启用 GSO 后仍达到 53,496 请求/秒（50,884–55,636），配对中位数为父版本的 2.39 倍。
在相同上限下，nginx 每份响应使用的数据报更少，几乎全部经 GSO 发送。nginx 每四个请求发起一次
发送调用，父版本为每个请求 0.64 次。单数据报开销和 GSO 分组仍可在另一条 QUIC 发送分支上继续优化。
[相同 UDP 负载上限的试次](raw/matched-mtu/trials.jsonl) · [对应的 UDP 计数](raw/udp-matched-per-request.csv)

## 接收路径改动

收到连续的包时，QUIC 直接扩展现有 ACK 区间。乱序包仍可合并两个区间，重复检测、ECN 计数及
最新包的 ACK 时间戳沿用原有规则。HTTP/3 省去 16 KiB 接收暂存区的清零，仅在至少有一个字段段
被 QPACK 阻塞时才逐流检查。QUIC 流直接保存首个可读片段，第二个片段需要等待时才分配队列。

| 试验 | 配对比值中位数 | 实测范围 | 提速轮数 | 结果 |
|:--|--:|--:|--:|:--|
| 直接扩展 ACK 区间 | 1.009 | 0.991–1.033 | 7/9 | 保留 |
| 跳过 HTTP/3 暂存区清零和空 QPACK 阻塞查询 | 1.016 | 1.005–1.027 | 9/9 | 保留 |
| 第二个片段等待时才分配 QUIC 接收队列 | 1.013 | 0.994–1.018 | 8/9 | 保留 |
| 连续 STREAM 负载跳过重组树，直接入队 | 1.006 | 0.990–1.025 | 5/9 | 撤回 |
| 直接从接收缓冲区解码完整 HEADERS | 1.005 | 0.922–1.026 | 6/9 | 撤回 |
| 直接扩展已关闭流 ID 的区间 | 1.000 | 0.991–1.074 | 4/9 | 撤回 |

每项试验只改服务端，压测端始终使用父版本的二进制程序。改动限定在接收处理。
发送调度、写入器和组包设置沿用父版本。

| 最终试验的服务端 | 请求/秒，中位数［范围］ | p50 (µs) | p99 (µs) | 服务端 CPU (µs/请求) |
|:--|--:|--:|--:|--:|
| PACE，合并三项改动 | 23,133［22,154–23,318］ | 2,714 | 3,369 | 43.13 |
| PACE 父版本 | 22,372［22,083–22,714］ | 2,813 | 3,435 | 44.48 |
| PACE v0.6.1 | 22,065［19,679–23,950］ | 2,919 | 3,568 | 45.10 |
| nginx | 60,454［59,640–63,436］ | 1,034 | 1,478 | 16.46 |

最终九轮轮换中，合并改动的配对中位数比父版本高 3.4%，比 v0.6.1 高 4.8%，两项均有七轮更快。
nginx 的吞吐量中位数仍为候选版本的 2.61 倍。单独剖析合并版本得到 HTTP/3 分帧每请求
约 4.39 µs，父版本的剖析值约为 6.05 µs。
[最终试次](raw/final/trials.jsonl) · [候选版本剖析](raw/final-record/stage-cpu.csv) ·
[候选版本 UDP 计数](raw/final-calls/udp-per-request.csv)

## 验证

全协议的 `xmake test -P . -j 1 -v` 在 macOS arm64 的 OpenSSL 和 AWS-LC 配置中分别通过
37 项和 36 项，在 NAS 的 epoll 和 io_uring 上各通过 38 项。四种配置的 HTTP/3 和 QUIC
各重复运行 20 次，全部通过。NAS 两种后端均通过 curl HTTP/3 互通，h3spec 未安装，需要权限的
TUN 用例已跳过。MinGW i386 和 x86-64 均编译、链接成功。clang-format 22、变更行
clang-tidy 22、双语文档和模块检查通过。216 次试验的原始直方图重算结果与汇总一致。

## 复现

需要 GCC 14、xmake、Python 3.11 或更高版本、支持 HTTP/3 的 curl、perf 和支持 HTTP/3 的 nginx。
从控制端将父版本和发布版标签导出到新目录，再从当前检出处传入基准驱动。以下目录名与驱动默认值一致。

```sh
git archive a9e62f36ec62c3f83cb678b495a30036c281e1f4 |
  nas.sh run 'mkdir -p p9-9-parent && tar -xf - -C p9-9-parent'
git archive v0.6.1 |
  nas.sh run 'mkdir -p p9-9-v061 && tar -xf - -C p9-9-v061'
tar -cf - benchmarks/results/http3-server-2026-12 |
  nas.sh run 'cd p9-9-parent && tar -xf -'
nas.sh sync "$PWD" p9-9-candidate
nas.sh build p9-9-v061 '
  dir=../p9-9-parent/benchmarks/results/http3-server-2026-12
  sh "$dir/build-release.sh" "$dir/release_peer.cpp"
'
for project in p9-9-parent p9-9-candidate; do
  nas.sh build "$project" '
    xmake f -P . -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/external \
      --tls=y --dns=y --quic=y --http2=y --http3=y --proxy=y --uring=y \
      --tests=y --examples=y --protocol_benchmarks=y -y &&
    xmake -P . -j 8 -y pace_external_peer
  '
done
nas.sh build p9-9-parent '
  gcc-14 -Wall -Wextra -Werror -O2 -shared -fPIC \
    benchmarks/results/http3-server-2026-12/udp_counts.c -ldl -o build/udp_counts.so
'
nas.sh bench p9-9-parent '
  set -e
  export PACE_IO_BACKEND=epoll
  script=benchmarks/results/http3-server-2026-12/run.py
  python3 "$script" build/repeat-baseline parent v061 nginx
  python3 "$script" build/repeat-stat parent v061 nginx --mode stat --trials 3 --seconds 4
  python3 "$script" build/repeat-profiles parent v061 nginx --mode record --trials 1 --seconds 4
  python3 "$script" build/repeat-calls parent v061 nginx --mode calls --trials 1 --seconds 4
  python3 "$script" build/repeat-final parent candidate v061 nginx \
    --server candidate=../p9-9-candidate/build/external/linux/x86_64/releasedbg/pace_external_peer
'
```

复跑相同 UDP 负载上限的对比时，在另一份父版本的 `src/quic/transport/handshake.cpp` 中，
将 `connection_state::start` 设置本地传输参数的部分加上 `local.max_udp = 1472;`，再构建客户端。
通过 `--client` 将该二进制交给同一驱动。用新输出目录以及 `--revision NAME=VALUE` 记录各试验的
源码版本。运行 `summarize.py`，选择 `pairs`、`profile`、`stat` 或 `calls`，并传入对应原始
试验目录，即可重算表格。
