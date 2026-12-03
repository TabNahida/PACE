<!-- source-hash: 4430a14e5957 -->
# 外部实现对比，2026 年 12 月

[English](README.md) · [性能报告](../../../docs/performance/comparisons.zh.md)

PACE 测试版本为 `239493d2d55b4c371f6375069fcbe6373a55c34d`，含 `e618836` 的 QUIC pacing 改动。
基准程序链接该版本的 PACE 库。Linux 主机是运行在 Intel Xeon E5-2683 v4 上的 Debian 13 x86-64
虚拟机，有 16 个 vCPU。所有流量走 IPv4 回环。单工作线程使用 CPU 4，四工作线程使用 CPU 4–7。
HTTP 压测端使用 CPU 8–15，串行 TLS 与单流 QUIC 测试使用 CPU 8。每套测试在 NAS 脚本的测量独占锁内完成。

## 实现和版本

| 实现 | 版本与源码 | 构建 |
|:--|:--|:--|
| PACE | `239493d2d55b4c371f6375069fcbe6373a55c34d` | xmake `releasedbg`，GCC 14，OpenSSL 3.5.7 密码库，epoll |
| nginx | 1.26.3，Debian `1.26.3-3+deb13u12` | 已安装，启用 HTTP/2 与 HTTP/3，运行时使用 OpenSSL 3.5.9 |
| H2O | 2.3.0-DEV，`18a1f0f0d08eafc648af9373b088a364ed29e61b` | GCC 14，CMake Release，关闭 MRuby，OpenSSL 3.5.9 |
| MsQuic | `v2.6.3`，`16ca4d8d785d34fb22285e7c652e477ac16475a5` | GCC 14，CMake Release，系统 OpenSSL 3.5.9，SecNetPerf |
| ngtcp2 | `v1.26.0`，`6a22a4d7a111f6b52391910e40ad3681a09cfb9c` | GCC 14，CMake Release，已编译 OpenSSL 辅助库。示例端点需要 libev 和 nghttp3 ≥1.18.0 的开发文件。 |
| quiche | `0.30.1`，`7ccccc7b7f4bd4ec6bc70219fdbe491024f5cb0b` | 已获取源码。主机缺少 Cargo 与 rustc。 |
| OpenSSL | `s_server` 3.5.9，Debian `3.5.9-1~deb13u1` | 系统二进制和动态库 |

H2O 自 2019 年起停止打发布标签，上游建议跟踪其当前分支。本次固定获取时的上游提交。
[H2O 发布说明](https://github.com/h2o/h2o/releases/tag/tag-no-more-releases)

## 测量方法

各用例轮换实现顺序，先测五轮。吞吐量范围重叠或中位数差距在 5% 以内时测九轮。单独复测一个用例时也测九轮。各指标汇总中位数、
最小值和最大值。延迟百分位依据各轮完成的请求计算，报告取各轮百分位数的中位数。逐轮记录含命令、
配置和工具输出。

- HTTP 服务端返回相同的 64 字节和 4,096 字节正文。PACE 通过公开协议处理函数构造缓冲响应，
  nginx 和 H2O 读取预热的静态文件。nginx 启用 `sendfile`、`tcp_nodelay` 和打开文件描述符缓存。
  三个实现的四工作线程 TCP 测试都使用 `SO_REUSEPORT`。每轮计时前发三个请求校验响应并预热页缓存。
  [nginx 指令](https://nginx.org/en/docs/http/ngx_http_core_module.html) · [H2O 指令](https://h2o.examp1e.net/configure/base_directives.html)
- TCP HTTP 压测端用四个线程。单工作线程测试用 32 条长连接，四工作线程用 64 条。HTTP/1.1 使用
  wrk 4.1.0，HTTP/2 使用 h2load 1.64.0，每条连接最多八条并发流。明文 HTTP/2 直接发送协议前言。
  压测持续两秒。加密用例使用同一份 P-256 证书、TLS 1.3、X25519 和 AES-128-GCM。从客户端启动前
  到退出后读取服务端进程组的 Linux 用户态和内核态 CPU 滴答数，求和后除以完成请求数，包含建连和
  关闭开销。h2load 延迟文件以一微秒精度记录每种延迟的出现次数。
- HTTP/3 使用一个工作线程。主机上的 h2load 缺少 `--h3`，因此共用 PACE 客户端。四个客户端线程
  共用八条长连接，每条连接上有八个循环发送请求的并发任务。nginx 和 H2O 启用 UDP 分段卸载，
  PACE 使用默认的 UDP 批处理和卸载路径。两秒的计时窗口包含客户端启动和建连。
  客户端核验每条已完成的响应，统计在窗口内完成的请求。
  [nginx QUIC 配置](https://nginx.org/en/docs/quic.html) · [H2O HTTP/3 指令](https://h2o.examp1e.net/configure/http3_directives.html)
- QUIC 使用一条连接和一条活跃的双向流。两个服务端都用 CUBIC，初始连接窗口 4 MiB、流窗口
  256 KiB。窗口更新使用各实现的策略。SecNetPerf 比较发送八字节请求后下载 64 MiB 的吞吐，以及同一
  已建连接上不断开新流收发 64 字节请求和回复的延迟。两个服务端共用 SecNetPerf 客户端，MsQuic
  服务端来自该示例。PACE 在原生 QUIC 流上实现同样的帧格式。示例补丁提供与 PACE 相同的证书，
  对齐窗口，并关闭无关监听器。[SecNetPerf](https://github.com/microsoft/msquic/tree/v2.6.3/src/perf)
- TLS 使用同一个 libssl 客户端串行建立 TCP 连接，校验证书、主机名、协商的版本、密钥交换组、套件和
  会话是否恢复。TLS 1.3 使用 AES-128-GCM，分别测试 X25519、P-256 和 P-256 ECDSA、RSA-2048 证书。
  TLS 1.2 测试使用对应的 ECDHE AES-128-GCM 套件，只测完整握手。TLS 1.2 ECDSA 证书的 X25519
  用例同时宣告 P-256 以支持签名证书，逐次检查实际交换组为 X25519。完整握手用例关闭票据，恢复用例
  每次连接发一张票据，首条连接用于获取票据且不计时。每轮测量 800 条连接，计时涵盖创建 TCP 套接字、
  建连和 `SSL_connect`。用完成次数除以各次计时之和得到速率。关闭阶段的票据处理与 `close_notify`
  在计时区间之外。[OpenSSL 服务端选项](https://docs.openssl.org/3.5/man1/openssl-s_server/)

## 复现

需要 GCC 14、CMake、Ninja、xmake、Python 3.11 或更新版本、curl、OpenSSL 3.5、wrk、h2load，
以及支持 HTTP/2 和 HTTP/3 的 nginx。在控制端将包含基准驱动及指定版本 PACE 源码的工作树同步到新的
NAS 目录。源码构建和 xmake 状态均保存在该目录下。

```sh
nas.sh sync "$PWD" external-repeat
nas.sh build external-repeat 'sh benchmarks/results/external-2026-12/build.sh'
nas.sh bench external-repeat '
  status=0
  driver=benchmarks/results/external-2026-12/run.py
  rev=239493d2d55b4c371f6375069fcbe6373a55c34d
  for suite in http h3 quic; do
    python3 "$driver" "$suite" "build/results/$suite" --commit "$rev" || status=1
  done
  python3 "$driver" tls build/results/tls --handshakes 800 --commit "$rev" || status=1
  exit "$status"
'
nas.sh fetch external-repeat/build/results "$PWD/build/external-repeat"
```

用 `--case` 选定一个用例。用 `--server-cpus`、`--single-cpu`、`--client-cpus` 和
`--latency-cpu` 调整 CPU 集。驱动记录 `--commit` 指定的 PACE 版本及可执行文件的哈希。
每次使用新的输出目录。给 HTTP/3 套件传入 `--profile pace --case h3-1-4096 --seconds 4` 可补跑一次采样。

## 原始记录

每套测试的目录含主机与工具清单、逐轮记录及 CSV 和 JSON 格式的中位数与范围汇总。用例目录内保存客户端输出、服务端输出
（如有）、绑核命令以及 nginx 和 H2O 的配置模板。模板和命令中的 `$RUN` 指临时测试数据目录。每套测试
依据清单内的命令重新生成证书与密钥。

HTTP/3 的 H2O 在 4 KiB 用例第九轮计时前有一次验证请求超时。原始测试记录完整保留。
报告中的 4 KiB 结果来自三种服务端重新测量的九轮，验证阶段允许 curl 重试。64 字节结果沿用原始
测试。独立的 `perf` 测试通过 `cpu-clock` 事件以 99 Hz 记录 PACE 的 CPU 自身采样。

[构建记录](raw/builds.txt) · [TCP HTTP](raw/http/trials.jsonl) · [首次 HTTP/3 测试](raw/h3/trials.jsonl) ·
[HTTP/3 复测](raw/h3-retry/trials.jsonl) · [QUIC](raw/quic/trials.jsonl) · [TLS](raw/tls/trials.jsonl) ·
[采样记录](raw/profiles/)
