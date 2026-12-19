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

- `host/host mdns=1/1` 表示成功解析了一个隐私主机名。示例只会主动连接与所选本机地址一致的 host 候选。浏览器也可能直接给出数字地址。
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

按实际情况替换网卡地址和程序路径。同机测试在两个 DataChannel 打开后由浏览器发起 ICE restart。双 NAT 驱动把两端的 UDP 套接字放在两个路由器后的不同网络命名空间，仅信令与测试页使用共享回环。驱动提供隔离的 STUN 服务，把已绑定的套接字交给 PACE，只允许实验对端的公网映射。隔离测试关闭 Chromium 主机地址隐藏，同机测试仍覆盖 mDNS。

`--relay` 阻断路由器之间的 UDP 直连，要求 PACE 分配、续期并释放 TURN 中继。`--weak` 在两个 WAN 出口分别加入 25 ms 延迟、5 ms 抖动、1% 丢包和 5% 乱序。复用流 ID 前，浏览器通过另一条通道确认旧通道已关闭。

用 `--restart` 替换 `--relay`，让路由器在 PACE 开始新 TURN 分配时中断旧直连映射。浏览器发起时要求原有通道迁移到中继，PACE 发起时保留直连作为对照。额外加上 `--keep-direct` 可复现旧直连可用时 Chromium 提名中继超时的问题。
