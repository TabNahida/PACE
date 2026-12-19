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
