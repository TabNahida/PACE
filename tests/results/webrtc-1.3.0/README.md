# WebRTC 1.3.0 浏览器验收

[逐组统计](measurements.md)按系统、浏览器版本和发起方列出候选、失败阶段、重传和计时。表头的链接指向同一目录中的逐次 JSON。运行 `python3 scripts/report_webrtc.py --check` 会校验字段、轮次、成对发起、时间顺序和统计结果。用 `python3 scripts/report_webrtc.py` 从原始记录重建表格。

每次使用新信令连接、ICE 凭据、密钥、UDP 套接字和浏览器页面。浏览器发起时 PACE 为 DTLS 主动方，PACE 发起时浏览器为主动方。每端各开一条可靠有序通道，检查文本、空消息和 65,536 字节二进制消息。重开通道后，浏览器、PACE 与 Python 分别核对 49,153 字节测试文件的长度和 SHA-256。测试报告不包含文件内容、信令地址、凭据或 SDP。`--profiles` 还要求双方收发可靠无序消息，并分别跑有序和无序的次数限制与寿命限制模式。

`ice` 是页面首次观察到 ICE connected 或 completed 的时间。`dtls` 和 `dcep` 取页面收到 PACE 确认的时间。三者从点击开始累计，包含信令与候选收集。`restart` 列用页面收到重启成功的时间减去收到重启请求的时间。`total` 包含整个过程以及测试等待。重启前后的候选对分别保留，最终路径的任一端使用 relay 就计为中继。失败计入尝试次数，耗时中位数仅取成功记录。

## macOS 同机

在 macOS 27.2.1 ARM64 上使用 kqueue、OpenSSL 3.5.7、Playwright 1.66.1 和 [信令示例](../../../examples/webrtc/README.zh.md)。`addr` 为浏览器与本机 PACE 共用的 IPv4 地址。

```sh
xmake f -c -m release --webrtc=y --websocket=y --http1=n --tls=n --examples=y -y
xmake build webrtc_signaling
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py \
  build/macosx/arm64/release/webrtc_signaling --address "$addr" \
  --profiles --require-mdns --repeat 5 --report macos-kqueue.json
```

20 次初次提名均解析了 mDNS 并选中 host/host。重启时 mDNS 解析与 ICE 检查可以并行，已认证的检查可以先完成。Chromium 的 10 次重启选中 host/prflx，Firefox 的 10 次选中 host/host。四组均未发生 PACE 端 SCTP DATA 重传。结果仅描述本机环境，未测试真实跨设备局域网或运营商 NAT。

## macOS 浏览器与 Linux 来宾

浏览器运行在 macOS 宿主机，PACE 运行在同一台机器的 Ubuntu 虚拟机内。按[跨机示例](../../../examples/webrtc/README.zh.md)转发回环 WebSocket，数据通道直接走虚拟网络。启用 `PACE_WEBRTC_RESTART=1` 和 `--profiles`，Chromium 与 Firefox 在 epoll、io_uring 下各由两侧分别发起一次。按浏览器指定获准使用的源地址后，8 个组合全部通过。初次和重启均选中 host/prflx，mDNS 各查询一次，均无命中。六种传输模式、重启后原通道双向收发与重开通道后的文件校验均通过，PACE 端 SCTP DATA 重传为 0。

首轮 [epoll](macos-linux-epoll.json) 和 [io_uring](macos-linux-io_uring.json) 指定了宿主机虚拟网桥的地址，Chromium 通过 4 次。Firefox 使用了主接口地址，4 次均在 PACE 校验对端地址时停止。旧驱动根据浏览器的 ICE 状态标为 `dtls`，原始记录保留该字段。汇总时，缺少 PACE 的 `selected` 记录就归到 `ice`。保持单地址限制和相同程序，单独指定 Firefox 的实际源地址后，[epoll](macos-linux-epoll-firefox.json) 和 [io_uring](macos-linux-io_uring-firefox.json) 各通过两次。

## Linux 双后端与隔离双 NAT

Ubuntu 26.10 ARM64 虚拟机使用 Linux 7.3.0-9、AWS-LC 5.12.0、coturn 4.18.0 和 Playwright 1.66.1。Chromium 161.0.8219.4 和 Firefox 162.0.1 都以真实浏览器引擎运行。表内计数已合并两种发起方向。Linux 上除注明外均覆盖 epoll 和 io_uring。各阶段使用不同的程序版本，不能把次数相加估算实网成功率。

| 环境和场景 | 记录名中的标记 | 成功 / 尝试 | 实际观测 |
|:--|:--|--:|:--|
| Linux 同机、mDNS 和 ICE 重启 | `host` | 24 / 24 | 初始 host/host，重启后各半为 host/host 和 host/prflx |
| 双 NAT，直连、强制中继和切断直连后重启 | `direct`、`relay`、`restart` | 48 / 48 | 三种场景各 16，含双向六种传输模式 |
| 直连和中继同时可用，另设阻断直连的对照 | `auto-*` | 30 / 32 | 两次 Firefox 由 PACE 发起时获得中继，未满足应选直连的断言 |
| 调整触发检查后重复自动选路 | `auto-*-trigger` | 32 / 32 | 允许直连的 24 次均选中直连，阻断的 8 次均选中中继 |
| Chromium 强制中继，跨越权限寿命 | `permission` | 4 / 4 | 两后端各有 1 次浏览器发起后等 305 秒再传，反向为即时对照 |
| 弱网，直连、中继和断路切换 | `weak-*` 无后缀 | 45 / 48 | 3 次 Firefox 在 DTLS 阶段超时 |
| 触发检查后重复弱网三场景，仅 epoll | `weak-*-trigger` | 24 / 24 | PACE 共重传 181 个 SCTP DATA 块 |
| 调整 DTLS 发包与通道就绪顺序后 | `host-*-packed`、`kqueue-packed` | 24 / 24 | Linux 同机 16，macOS 同机 8 |
| 调整后弱网三场景 | `weak-*-packed` | 40 / 40 | 直连 8、中继 16、断路切换 16，共重传 330 个 DATA 块 |
| 旧直连仍可用，默认中继优先级 | `keep-direct` 无后缀 | 4 / 8 | Firefox 4 次成功，Chromium 两个发起方向在两种后端均超时 |
| 旧直连仍可用，主动提高替代路径优先级 | `keep-direct-*-priority` | 16 / 16 | 全部从 srflx/srflx 切换到 relay/srflx |
| 切断旧直连后迁移 | `restart-*-priority` | 8 / 8 | 原通道在新路径继续双向收发 |
| 弱网下切断旧直连后迁移 | `weak-restart-*-priority` | 16 / 16 | 共重传 125 个 DATA 块 |

### 如何判断问题

- **自动选路**。第一包到达时远端 NAT 映射可能还没建立。若已经有未完成的请求，收到经过认证的对端检查后，在下一个可发送时刻发起新的事务。保留对原事务迟到响应的处理，提名仍需独立确认。
- **弱网**。每个 WAN 出口施加 25 ms 延迟、5 ms 抖动、1% 丢包与 5% 乱序。复测前将完整 DTLS 记录按发送顺序装入最多 1200 字节的数据报，避免 `ChangeCipherSpec` 和 `Finished` 分开乱序。页面等待数据通道打开再回复。复测结果不能排除低概率超时。一次旧驱动在数据全部通过后等待 coturn 退出超时，现将清理等待从 5 秒放宽到 15 秒，建连和传输期限不变。
- **保留旧直连**。对照中 Chromium 能回答新路径的检查，仍使用原来的可写候选对。示例在明确迁往 TURN 的新一代中使用 [`prefer_for_restart()`](../../../docs/reference/p2p/README.zh.md)，中继类型偏好值改为 105，原 srflx 为 100。保留旧直连时，Chromium 和 Firefox 各 8 次成功，切换耗时中位数分别约 210 和 74 ms。此选项不替代控制方的提名。旧记录里页面关闭导致的 `transfer` 若已有 `restart` 而没有 `restarted`，汇总按重启阶段计，原始记录保持不变。

### 复现

[环境准备](../../../examples/webrtc/README.zh.md#linux-网络测试)包括浏览器、Python 虚拟环境、coturn 和命名空间工具。以下命令在专用 Linux 测试机上运行。驱动使用隔离路由和临时 TURN 服务。只向浏览器与被测程序传递需要的本地地址和套接字。每次运行应选择单独的输出文件。

```sh
backend=epoll
bin="$PWD/build/linux/arm64/release/webrtc_signaling"
sudo env PACE_IO_BACKEND="$backend" "$VIRTUAL_ENV/bin/python" tests/interop/webrtc_nat.py \
    "$bin" --restart --keep-direct --profiles --repeat 2 --report "keep-direct-$backend.json"
```

将后端改为 `io_uring` 可验证另一条 I/O 路径。用 `--weak --restart` 测弱网切换，用 `--automatic --profiles` 测自动直连，追加 `--relay` 会阻断直连。`--relay --permission-cycle` 单独检查权限续期。以上结果不覆盖真实跨设备局域网、运营商 NAT 或外部 TURN 服务。
