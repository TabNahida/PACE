# 本机 WebRTC ICE 和 DTLS 检查

[English](README.md)

在**同一台机器**上启动浏览器和 PACE，通过回环 WebSocket 交换单个数据媒体段的 offer 和 answer。示例在双方完成 ICE 和 DTLS 1.2 双向认证、PACE 解密浏览器的 SCTP INIT 后关闭。当前尚未建立 SCTP 关联或打开 DataChannel。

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
- `SCTP INIT bytes=...` 表示 PACE 收到并解密了浏览器的首个 SCTP 数据报。页面还要求浏览器报告连接成功。

[浏览器驱动](../../tests/interop/webrtc_browser.py)会在随机回环端口提供此页面并测试两个发起方向。需要 Python 3.10 以上和 Playwright。请在测试环境中安装浏览器依赖。

```sh
python3 -m pip install playwright==1.66.1
python3 -m playwright install --with-deps --only-shell chromium firefox
python3 tests/interop/webrtc_browser.py build/linux/x86_64/release/webrtc_signaling --address 192.168.1.20 --require-mdns
```

按本机构建平台调整二进制路径。可选参数 `--require-mdns` 要求本次运行中至少一次成功解析组播地址。无需公共信令、STUN 或 TURN 服务。
