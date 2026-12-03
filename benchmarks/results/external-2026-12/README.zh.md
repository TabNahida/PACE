<!-- source-hash: 60a466606449 -->
# 外部实现对比，2026 年 12 月

[English](README.md) · [性能报告](../../../docs/performance/comparisons.zh.md)

基于 TCP 的 HTTP 和 TLS 结果使用 PACE `239493d2d55b4c371f6375069fcbe6373a55c34d`。
加入 quiche 的 QUIC 和 HTTP/3 测试使用 `7952b3b725fe2ee1469d502ad32ba45730e690ad`。
此前加入 ngtcp2 的复测使用 `087887155d7db246f0877ee25b07927c70e62b9c`，两次的库源码相同。
Linux 主机是运行在 Intel Xeon E5-2683 v4 上的 Debian 13 x86-64
虚拟机，有 16 个 vCPU。所有流量走 IPv4 回环。单工作线程使用 CPU 4，四工作线程使用 CPU 4–7。
HTTP 压测端使用 CPU 8–15，串行 TLS 与单流 QUIC 测试使用 CPU 8。每套测试在 NAS 脚本的测量独占锁内完成。

## 实现和版本

| 实现 | 版本与源码 | 构建 |
|:--|:--|:--|
| PACE | 基于 TCP 的 HTTP 和 TLS 使用 `239493d`，含 quiche 的 QUIC 和 HTTP/3 测试使用 `7952b3b` | xmake `releasedbg`，GCC 14，OpenSSL 3.5.7 密码库，epoll |
| nginx | 1.26.3，Debian `1.26.3-3+deb13u12` | 已安装，启用 HTTP/2 与 HTTP/3，运行时使用 OpenSSL 3.5.9 |
| H2O | 2.3.0-DEV，`18a1f0f0d08eafc648af9373b088a364ed29e61b` | GCC 14，CMake Release，关闭 MRuby，OpenSSL 3.5.9 |
| MsQuic | `v2.6.3`，`16ca4d8d785d34fb22285e7c652e477ac16475a5` | GCC 14，CMake Release，系统 OpenSSL 3.5.9，SecNetPerf |
| ngtcp2 | `v1.26.0`，`6a22a4d7a111f6b52391910e40ad3681a09cfb9c` | GCC 14，CMake Release，OpenSSL 3.5.9，libev 4.33，另在测试目录内构建 nghttp3 `v1.18.0`（`dbfc24286138cb0b6490160e7ca87fe1ce6722a0`） |
| quiche | `0.28.0`，`a9cb314563a5c13791bd7e5a1e32821e53114e75` | Rust 与 Cargo 1.85.1，Cargo Release，源码附带的 BoringSSL，示例程序关闭可选的 qlog 与 sfv 功能 |
| OpenSSL | `s_server` 3.5.9，Debian `3.5.9-1~deb13u1` | 系统二进制和动态库 |

H2O 自 2019 年起停止打发布标签，上游建议跟踪其当前分支。本次固定获取时的上游提交。
[H2O 发布说明](https://github.com/h2o/h2o/releases/tag/tag-no-more-releases)

quiche 0.28.0 要求 Rust 1.85，替代已撤回的 0.27.0。从 0.29.0 起最低要求为 1.88，
高于 Debian 主机上的 Rust 与 Cargo 1.85.1。
[0.28.0 清单](https://github.com/cloudflare/quiche/blob/0.28.0/quiche/Cargo.toml) ·
[0.28.0 发布说明](https://github.com/cloudflare/quiche/releases/tag/0.28.0) ·
[0.29.0 发布说明](https://github.com/cloudflare/quiche/releases/tag/0.29.0)

## 测量方法

各用例轮换实现顺序，先测五轮。吞吐量范围重叠或中位数差距在 5% 以内时测九轮。单独复测一个用例时也测九轮。各指标汇总中位数、
最小值和最大值。延迟百分位依据各轮完成的请求计算，报告取各轮百分位数的中位数。逐轮记录含命令、
配置和工具输出。

- HTTP 服务端返回相同的 64 字节和 4,096 字节正文。PACE 通过公开协议处理函数构造缓冲响应，
  nginx、H2O、ngtcp2 和 quiche 读取预热的静态文件。nginx 启用 `sendfile`、`tcp_nodelay` 和打开文件描述符缓存。
  三个实现的四工作线程 TCP 测试都使用 `SO_REUSEPORT`。每轮计时前发三个请求校验响应并预热页缓存。
  [nginx 指令](https://nginx.org/en/docs/http/ngx_http_core_module.html) · [H2O 指令](https://h2o.examp1e.net/configure/base_directives.html)
- TCP HTTP 压测端用四个线程。单工作线程测试用 32 条长连接，四工作线程用 64 条。HTTP/1.1 使用
  wrk 4.1.0，HTTP/2 使用 h2load 1.64.0，每条连接最多八条并发流。明文 HTTP/2 直接发送协议前言。
  压测持续两秒。加密用例使用同一份 P-256 证书、TLS 1.3、X25519 和 AES-128-GCM。从客户端启动前
  到退出后读取服务端进程组的 Linux 用户态和内核态 CPU 滴答数，求和后除以完成请求数，包含建连和
  关闭开销。h2load 延迟文件以一微秒精度记录每种延迟的出现次数。
- HTTP/3 使用一个工作线程。主机上的 h2load 缺少 `--h3`，因此共用 PACE 客户端。四个客户端线程
  共用八条长连接，每条连接上有八个循环发送请求的并发任务。nginx 和 H2O 启用 UDP 分段卸载，
  PACE 和 ngtcp2 使用默认的 UDP 批处理和卸载路径。ngtcp2 使用上游 OpenSSL 示例，quiche 使用关闭
  Retry 的 HTTP/3 示例模式。两者都提供同一组静态文件，quiche 示例会为每个请求将文件读入缓冲区。
  两秒的计时窗口包含客户端启动和建连。
  客户端核验每条已完成的响应，统计在窗口内完成的请求。
  [nginx QUIC 配置](https://nginx.org/en/docs/quic.html) · [H2O HTTP/3 指令](https://h2o.examp1e.net/configure/http3_directives.html)
- QUIC 使用一条连接和一条活跃的双向流。所有服务端都用 CUBIC，初始连接窗口 4 MiB、流窗口
  256 KiB。窗口更新使用各实现的策略。SecNetPerf 比较发送八字节请求后下载 64 MiB 的吞吐，以及同一
  已建连接上不断开新流收发 64 字节请求和回复的延迟。所有服务端共用一个客户端及同一份 P-256 ECDSA
  证书。PACE 在原生 QUIC 流上实现 SecNetPerf 帧格式。ngtcp2 新增一个 OpenSSL 示例目标，将 HTTP/0.9
  示例的流编解码改为支持 `perf` ALPN 和 SecNetPerf 帧格式。示例保留自身的包收发及传输设置，密码套件、
  密钥交换组、拥塞控制和初始窗口按命令参数设置。构建也生成 ngtcp2 的 HTTP/3 示例客户端 `osslclient`。
  quiche 示例服务端增加 SecNetPerf 模式，读取同样的请求前缀，复用填零的缓冲区发送指定长度的响应。
  它沿用示例的包收发路径并关闭 Retry。MsQuic 使用 epoll 收发，客户端和服务端均关闭 ECN。
  其示例补丁对齐窗口与证书设置，并关闭无关监听器。
  [ngtcp2 示例](https://github.com/ngtcp2/ngtcp2/tree/v1.26.0/examples) · [SecNetPerf](https://github.com/microsoft/msquic/tree/v2.6.3/src/perf)
- TLS 使用同一个 libssl 客户端串行建立 TCP 连接，校验证书、主机名、协商的版本、密钥交换组、套件和
  会话是否恢复。TLS 1.3 使用 AES-128-GCM，分别测试 X25519、P-256 和 P-256 ECDSA、RSA-2048 证书。
  TLS 1.2 测试使用对应的 ECDHE AES-128-GCM 套件，只测完整握手。TLS 1.2 ECDSA 证书的 X25519
  用例同时宣告 P-256 以支持签名证书，逐次检查实际交换组为 X25519。完整握手用例关闭票据，恢复用例
  每次连接发一张票据，首条连接用于获取票据且不计时。每轮测量 800 条连接，计时涵盖创建 TCP 套接字、
  建连和 `SSL_connect`。用完成次数除以各次计时之和得到速率。关闭阶段的票据处理与 `close_notify`
  在计时区间之外。[OpenSSL 服务端选项](https://docs.openssl.org/3.5/man1/openssl-s_server/)

## 复现

需要 GCC 14、CMake、Ninja、xmake、Python 3.11 或更新版本、支持 HTTP/3 的 curl、OpenSSL 3.5、
libev 开发文件和支持 HTTP/3 的 nginx。在控制端将包含基准驱动及指定版本 PACE 源码的工作树同步到新的
NAS 目录。源码构建和 xmake 状态均保存在该目录下。ngtcp2 `v1.26.0` 要求 nghttp3 至少为 1.18.0，
而主机的 `libnghttp3-dev` 为 1.8.0，因此在测试目录内从源码构建 nghttp3。

```sh
nas.sh sync "$PWD" external-repeat
nas.sh build external-repeat 'sh benchmarks/results/external-2026-12/build.sh'
nas.sh build external-repeat 'sh benchmarks/results/external-2026-12/build.sh quiche'
nas.sh bench external-repeat '
  status=0
  driver=benchmarks/results/external-2026-12/run.py
  rev=7952b3b725fe2ee1469d502ad32ba45730e690ad
  python3 "$driver" quic build/results/quic-quiche --commit "$rev" || status=1
  python3 "$driver" h3 build/results/h3-quiche --commit "$rev" || status=1
  exit "$status"
'
nas.sh fetch external-repeat/build/results "$PWD/build/external-repeat"
```

用 `--case` 选定一个用例。用 `--server-cpus`、`--single-cpu`、`--client-cpus` 和
`--latency-cpu` 调整 CPU 集。驱动记录 `--commit` 指定的 PACE 版本及可执行文件的哈希。
每次使用新的输出目录。给 HTTP/3 套件传入 `--profile pace --case h3-1-4096 --seconds 4` 可补跑一次采样。
复现原先基于 TCP 的 HTTP 和 TLS 测试时，使用 `239493d` 构建 PACE，运行 `http` 和 `tls` 套件，
TLS 套件传入 `--handshakes 800`。TCP HTTP 套件还需要 wrk、h2load 和支持 HTTP/2 的 nginx。
quiche 构建使用 Cargo 的默认主目录。[Cargo.lock 快照](quiche.Cargo.lock)固定了 Cargo 1.85.1
在优先选择当前 Rust 兼容版本时解析出的依赖。

## 原始记录

每套测试的目录含主机与工具清单、逐轮记录及 CSV 和 JSON 格式的中位数与范围汇总。用例目录内保存客户端输出、服务端输出
（如有）、绑核命令以及 nginx 和 H2O 的配置模板。模板和命令中的 `$RUN` 指临时测试数据目录。每套测试
依据清单内的命令重新生成证书与密钥。

加入 quiche 后首次轮测 HTTP/3 时，H2O 的 64 字节用例有一次就绪检查超时。随后沿用相同设置
重跑整套轮测，4 KiB 用例发生就绪检查超时。报告采用复测中完整的 64 字节轮测和首次运行中完整的
4 KiB 轮测。[加入 quiche 后的首次 HTTP/3 轮测](raw/h3-quiche-first/trials.jsonl) ·
[加入 quiche 后的 HTTP/3 复测](raw/h3-quiche-repeat/trials.jsonl)

保留首次 HTTP/3 测试及 4 KiB 重试测试的记录。首次测试中，H2O 在 4 KiB 用例第九轮计时前有一次
验证请求超时。本次 HTTP/3 复测沿用 4 KiB 重试测试的验证重试设置。首次 QUIC 的记录也予以保留。
独立的 `perf` 测试通过 `cpu-clock` 事件以 99 Hz 记录 PACE 的 CPU 自身采样。

[quiche 构建记录](raw/builds-quiche.txt) · [含 quiche 的 QUIC 测试](raw/quic-quiche/trials.jsonl)

[复测构建记录](raw/builds-rerun.txt) · [QUIC 复测](raw/quic-rerun/trials.jsonl) ·
[HTTP/3 复测](raw/h3-peers/trials.jsonl) · [复测采样](raw/profiles-rerun/)

[原始构建记录](raw/builds.txt) · [TCP HTTP](raw/http/trials.jsonl) · [TLS](raw/tls/trials.jsonl) ·
[首次 HTTP/3 测试](raw/h3/trials.jsonl) · [原 HTTP/3 重试](raw/h3-retry/trials.jsonl) ·
[首次 QUIC 测试](raw/quic/trials.jsonl) · [原始采样](raw/profiles/)
