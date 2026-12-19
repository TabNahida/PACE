<!-- source-hash: 8c407ec65be4 -->
# 本机 WebRTC DataChannel 检查

[English](README.md)

在**同一台机器**上启动浏览器和 PACE，通过回环 WebSocket 交换单个数据媒体段的 offer 和 answer。双方完成 ICE 和 DTLS 1.2 双向认证后，在同一条 SCTP 关联上各开一条可靠有序通道。关闭 WebSocket 后，每条通道双向收发 UTF-8 文本、空文本、空二进制和 64 KiB 二进制消息。

随后 PACE 关闭自己发起的通道，复用流 ID 重开，并向浏览器请求一份文件。开始前可选择不超过 65536 字节的本机文件。留空时页面会生成 49153 字节的随机样本。PACE 只在内存中处理文件，通过新通道返回长度和 SHA-256 摘要，由浏览器核对并回复确认。

## 运行

在仓库根目录构建示例，仅将示例目录作为网页目录。

```sh
xmake f -c -m release --webrtc=y --websocket=y --examples=y --http1=n --tls=n -y
xmake build webrtc_signaling
python3 -m http.server 8000 --bind 127.0.0.1 --directory examples/webrtc
```

另开一个终端，将示例地址换成本机正在使用的网卡 IPv4 地址。浏览器往往不会提供回环候选。

```sh
xmake run webrtc_signaling 192.168.1.20 8000
```

打开 PACE 打印的一次性网址，选择 **Browser offers** 或 **PACE offers**。下一轮请重新运行 C++ 程序并打开新网址。两个命令的网页端口必须一致。示例检查网页 Origin、WebSocket Host 和随机路径。请勿分享该网址。PACE 每次生成新的 P-256 密钥和自签名证书。双方通过信令交换 SHA-256 指纹。跨机应用需要保密且经过认证的信令。

## 读懂结果

- `host/host mdns=1/1` 表示成功解析了一个隐私主机名。示例默认只会主动连接与所选本机地址一致的 host 候选。浏览器也可能直接给出数字地址。
- `host/prflx` 表示 PACE 从通过认证的入站 ICE 请求学到了对端地址。组播不可用时仍可能通过此路径连通。
- `DTLS verified role=active` 表示浏览器发起 SDP 协商，PACE 主动握手。由 PACE 发起协商时，浏览器主动握手，PACE 显示 `role=passive`。
- `DCEP opened` 表示双方各自打开了一条通道。DTLS 主动方使用偶数流 ID，被动方使用奇数流 ID。
- 页面显示 `Bidirectional DataChannel passed` 且 PACE 输出 `DataChannel passed reopened=...`，表示双向传输和重开后的文件校验通过。自动化驱动还会独立计算摘要。

[浏览器驱动](../../tests/interop/webrtc_browser.py)会在随机回环端口提供此页面并测试两个发起方向。需要 Python 3.10 以上和 Playwright。请在测试环境中安装浏览器依赖。

```sh
python3 -m pip install playwright==1.66.1
python3 -m playwright install --with-deps --only-shell chromium firefox
python3 tests/interop/webrtc_browser.py build/linux/x86_64/release/webrtc_signaling --address 192.168.1.20 --require-mdns
```

按本机构建平台调整二进制路径。可选参数 `--require-mdns` 要求本次运行中至少一次成功解析组播地址。无需公共信令、STUN 或 TURN 服务。

## Linux 网络测试

在一次性 Linux 虚拟机中安装 Python 3.12+、Playwright 浏览器、iproute2、nftables、setpriv 和 coturn。双 NAT 驱动使用 sudo 创建网络命名空间并设置流量控制，降权后运行浏览器、PACE 和 coturn。请使用安装 Playwright 时的 Python 解释器。

```sh
peer=build/linux/arm64/release/webrtc_signaling
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py "$peer" --address 192.168.5.15 --require-mdns
sudo env PACE_IO_BACKEND=epoll "$(command -v python3)" tests/interop/webrtc_nat.py "$peer"
sudo env PACE_IO_BACKEND=io_uring "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --relay --weak
```

按实际情况替换网卡地址和程序路径。设置 `PACE_WEBRTC_RESTART=1` 后，同机测试在两个 DataChannel 打开后由原发起方启动新一代 ICE。第一组由浏览器重新发送 offer，第二组由 PACE 发起，两条通道都保持打开。双 NAT 驱动把两端的 UDP 套接字放在两个路由器后的不同网络命名空间，仅信令与测试页使用共享回环。驱动提供隔离的 STUN 服务，把已绑定的套接字交给 PACE，只允许实验对端的公网映射。隔离测试关闭 Chromium 主机地址隐藏，同机测试仍覆盖 mDNS。

`--relay` 阻断路由器之间的 UDP 直连，要求 PACE 分配、续期并释放 TURN 中继。`--weak` 在两个 WAN 出口分别加入 25 ms 延迟、5 ms 抖动、1% 丢包和 5% 乱序。复用流 ID 前，浏览器通过另一条通道确认旧通道已关闭。

用 `--restart` 替换 `--relay`，让路由器在 PACE 开始新 TURN 分配时中断旧直连映射。两种发起方向都要求原通道迁移到中继。加上 `--keep-direct` 可以保留旧直连。示例在只提供中继的重启阶段先调用 `prefer_for_restart()` 再生成 SDP，让浏览器优先检查新中继而非旧的 srflx 候选。普通中继回退仍保持较低的优先级。详见[测试报告](../../tests/results/webrtc-1.3.0/README.md)。

## 传输模式与计时

`--profiles` 增加可靠无序，以及重传次数或存活时间限制与有序、无序组合出的四种模式。
两端都主动打开每一种通道，核对协商参数和 4097 字节的分片传输。由于受限模式允许丢包，
这组检查应在无额外丢包的路径上运行。默认可靠通道仍验证空消息、大消息、二进制、重置和流复用。

```sh
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py "$peer" \
  --address 192.168.1.20 --profiles --require-mdns --repeat 3 --report local.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --automatic --profiles --repeat 3 --report direct.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --automatic --relay --profiles --repeat 3 --report fallback.json
sudo "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --relay --permission-cycle --report renewal.json
```

`--automatic` 预分配中继并同时发送两条路径的候选。直连可用时验证优先直连，叠加 `--relay`
阻断直连映射后验证自动选用中继。较长的强制中继测试保持 Chromium 发起的会话 305 s，
再实际传输数据验证权限续期。命名空间命令需要可丢弃的 Linux 环境。报告由调用者身份写入。

两个驱动均可用 `--repeat` 为每种浏览器与发起方向指定重复次数。命名空间驱动支持 1–10 轮，
直连、中继和重启的每条路径都使用新套接字。将浏览器报告单独放在一个目录中，文件名用小写，
例如 `direct.json`。运行 `python3 scripts/report_webrtc.py DIRECTORY` 可按自己的数据生成
[统计表](../../tests/results/webrtc-1.3.0/measurements.md)。加 `--check` 核对已有表格。

JSON 的 `attempts` 包含浏览器和版本、发起方、实际后端、从 PACE 视角看到的双方候选类型、
mDNS 计数、重传次数、结果及所处阶段。`elapsed_ms` 以点击按钮为起点，记录各阶段累计用时。
`ice` 是浏览器第一次报告 connected 或 completed 的时刻，`dtls` 和 `dcep` 是浏览器收到 PACE 的
验证与开通通知的时刻。`restart` 与 `restarted` 分别标记重新协商开始和新路径确认，二者之差是切换用时。
`restart_remote` 是切换后的远端候选类型。重启时若经过认证的检查先确认允许的对端反射地址，
就取消尚未完成的 mDNS 查询。`transfer` 包含复用流和校验文件。失败时保留已有的计时。
报告不会存储地址、网址、SDP、口令或文件数据。`--require-mdns` 等整组检查以进程退出码为准。

## 两台主机与经过认证的信令

在浏览器所在主机为经授权的测试机配置 SSH 别名，预先核对主机密钥并配置非交互登录。
在测试机的绝对路径下放置同版示例程序。驱动为每次尝试启动一个对端，只在两端回环接口之间转发
一个 WebSocket 端口。HTTP 页面留在浏览器所在主机。ICE、DTLS 和 SCTP 直接走网络。

```sh
python3 tests/interop/webrtc_browser.py /opt/pace/webrtc_signaling \
  --peer-host pace-test --peer-bind 192.168.1.21 --address 192.168.1.20 \
  --profiles --repeat 3 --report lan.json
```

替换 `pace-test` 和两个地址。`--peer-bind` 对应远端 PACE 的本地接口。`--address` 是 PACE 唯一允许的
浏览器 IPv4 地址。可以通过 `--ssh-config` 指定 SSH 配置文件。
在多网卡主机上，Chromium 和 Firefox 可能选择不同的源地址。遇到这种情况，用 `--browser chromium`
和 `--browser firefox` 分开运行，分别指定获准使用的源地址和不同的 `--report` 路径。浏览器显示
ICE 已连接时，PACE 可能尚未接受对端地址。排查 DTLS 前，先确认 PACE 日志中出现了 `selected`。

跨 NAT 测试时用 `--stun IPv4:端口` 指定双方都有权使用的 STUN 服务，将 `--address` 设置为预期的浏览器
**公网** IPv4 地址。两端都需要收集到区别于本地地址的映射。此项验证直连能力，没有默认公共服务，
也不会自动退回 TURN。请单独记录网络类型，报告中避免写入联系方式或凭据。
NAT 类型或过滤策略都可能使直连失败。
