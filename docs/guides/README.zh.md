<!-- source-hash: fa8f27d9f334 -->
# 指南

[English](README.md) · [文档](../README.zh.md)

针对具体任务的做法。每篇指南都可以单独阅读，前提是你已经从[教程](../tutorial/README.zh.md)掌握了基础；准确的签名
和默认值见[参考](../reference/README.zh.md)。

| 指南 | 适用场景 |
|:--|:--|
| [运行多协议服务器](multi-protocol-server.zh.md) | 通过 HTTP/1.1、HTTP/2 和 HTTP/3 提供多个站点，每个站点有自己的 TLS 证书，把 http 重定向到 https，运行工作线程，优雅停止并重新加载证书 |
| [HTTP 配置与常用做法](http-recipes.zh.md) | 控制响应何时完成与何时关闭连接，保留显式的监听器，启用 HTTPS，复用连接，设置上限，在接收消息体之前检查头部 |
| [协议调优](protocol-tuning.zh.md) | 复用缓冲区，为 TCP、UDP、DNS、TLS、WebSocket、HTTP/1、HTTP/2、HTTP/3 和 QUIC 设置截止时间与并发上限，把工作放到工作线程上 |
| [CONNECT-UDP](connect-udp.zh.md) | 经 HTTP 代理转发 UDP、DNS 或 QUIC |
| [TUN 设备](tun-devices.zh.md) | 在 Linux（包括多队列）、Android、macOS、FreeBSD 上从 TUN 设备读写 IP 数据包，或在 Windows 上使用 Wintun |
| [打开经过认证的 CBC 报文](crypto-packets.zh.md) | CBC 解密前验证 ESP 报文的 HMAC |

更多指南会随 1.0 的协议工作陆续加入：反向代理、SNI 路由、自定义拥塞控制、中继与隧道、SOCKS5 和
ECH。
