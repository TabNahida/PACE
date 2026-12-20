<!-- source-hash: f322a2b42011 -->
# WebRTC 数据通道

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::webrtc` 是实验性纯数据端点，使用 UDP ICE、DTLS 1.2 和 SCTP，通道在关联内协商。
任一端都能发送 offer，也都能主动打开通道。只处理一个活动的数据媒体段和一条 SCTP 关联。
目前不支持音视频轨道、SCTP 消息交织、带外协商通道 ID，也不提供托管信令服务。

源码构建启用 `--webrtc=y`，包含 `<pace/webrtc.hpp>`（`PACE_HAS_WEBRTC`），链接 `pace_webrtc`
或导入 `pace.webrtc`。这会启用 [P2P](../p2p/README.zh.md) 和 DNS。只有[浏览器示例](../../../examples/webrtc/README.zh.md)
需要 WebSocket。浏览器数据通道始终启用经过认证的 DTLS。

## 速览

| 步骤 | 输入 | 结果 |
|:--|:--|:--|
| 交换经过认证的信令 | `data_description` 和本地 ICE 候选 | 已解析的 `remote_session` |
| 提名 | 经授权的数值候选和 `ice_role` | 运行中的 `udp_session` |
| 认证 | 本地身份和双方描述 | `dtls_session` |
| 建立关联 | DTLS 连接和双方描述 | 运行中的 `sctp_association` |
| 打开或接受通道 | 标签、协议和传输选项 | `data_channel` |

## 类型与函数

### 信令与 ICE

应用负责提供保密且经过身份认证的信令。创建 P-256 身份，用 `certificate_fingerprint` 公布叶证书 DER 的摘要。
`matches_fingerprint` 将证书和 SDP 中的指纹进行比对。`open_dtls` 在握手时还会验证对端持有相应私钥。

- 在 `data_description` 中填写 ICE 凭据、媒体 ID、指纹、setup 角色、SCTP 端口和接收大小。
  offer 使用 `actpass`，answer 使用 `active` 或 `passive`。单个绑定地址用 `format_description`，
  完整候选集用 `format_gathered`，增量信令先用 `format_trickle`，再逐项用 `format_candidate`。
- `remote_session::set_description` 解析 SDP。`add_candidate` 可先于 SDP 调用，空字符串表示候选结束。
  重复和非 UDP 候选返回 false。`peer()` 返回快照。解析过程没有网络 I/O。用 `resolve_mdns` 在指定接口解析
  单标签 `.local` 地址，超时返回 `std::nullopt`。开始检查前必须筛选**所有**目标。
- 本命名空间重新导出 [P2P](../p2p/README.zh.md) 的 `credentials`、`make_credentials`、`candidate`、
  `binding_transaction`、`endpoint_policy`、`remote_candidates`、`gather`、`check_pair`、`connect`、`ice_role`、`udp_session`、`open_udp`，
  以及中继接口 `turn_server`、`allocate_turn`、`turn_allocation`、`open_turn`、`ice_options`、
  `with_relay`、`open_ice`。DTLS 需要托管会话。握手前先启动它的 `run()` 任务。
- 重启时保持本地 SDP 源 ID 并递增版本。`remote_session::restart` 会返回单独的新一代描述。
  凭据必须更新，媒体 ID、指纹、setup、SCTP 端口和消息上限必须保持不变。
  用相同角色完成新会话提名，调用 `udp_session::restart` 后再提交新描述。保留正在运行的 DTLS 和 SCTP。

### DTLS 与 SCTP

`receive_client_hello` 消耗被动端的第一轮握手报文，返回用于诊断的 `dtls_client_hello`。
应用连接应在全新路径上直接调用 `open_dtls`。它认证双方，返回的会话提供 `active()` 和 `peer_certificates()`。
DTLS 客户端打开偶数流，服务端打开奇数流。该选择取决于 DTLS 角色，与 ICE 角色相互独立。

按照 [RFC 6347 第 4.1.1 节](https://www.rfc-editor.org/rfc/rfc6347.html#section-4.1.1)，PACE 把完整的握手记录
按顺序装入不超过 1200 字节的 UDP 数据报。`ChangeCipherSpec` 和 `Finished` 放在同一个数据报里，
避免两者在网络中乱序。每条记录仍有独立序号。

收发原始加密数据报时用 `dtls_session::send` 和 `receive`，最多同时一个读和一个写。
使用 [DataChannel](https://www.rfc-editor.org/rfc/rfc8831.html) 时，把该连接交给 `sctp_association` 独占。
在任务组内启动一次 `run()`。`open(label, protocol)` 会等待对端的
[DCEP](https://www.rfc-editor.org/rfc/rfc8832.html) 确认。`accept()` 返回对端打开的通道，停止后返回
`std::nullopt`。可在通道上查询 `id()`、`label()`、`protocol()` 和 `options()`。

`open(label, protocol, options)` 接受 `data_channel_options`。有序性和可靠性可分别选择。

| 字段 | 默认值 | 含义 |
|:--|:--|:--|
| `ordered` | `true` | 设为 `false` 时，完整消息可以越过同一流上尚未收到的数据 |
| `max_retransmits` | 未设置 | 每个分片允许的重传次数，零表示只允许初次发送 |
| `max_packet_lifetime` | 未设置 | 从消息入队开始计时的存活时间，单位为毫秒，包含等待发送窗口的时间 |

两项限制都留空即为可靠传输。最多设置一项。设置限制需要双方已协商
[PR-SCTP](https://www.rfc-editor.org/rfc/rfc3758.html)。放弃传输时以整条消息为单位。控制消息始终可靠传递。
发送成功表示消息已入队，需要确认送达时应由应用层应答。

`send_text` 接受 UTF-8，`send_binary` 接受字节，两者都会等待队列出现空间。`receive()` 返回可选的
`channel_message`，内含 `std::string` 或 `std::vector<std::byte>`。空消息保留类型。关闭并排空后返回
`std::nullopt`。入队前可查询 `max_send_size()`。`stats()` 返回 `sctp_stats`，包含 DATA 收发数、重传数、
队列字节数、已打开通道数、是否协商部分可靠传输、已放弃的消息数和双向 FORWARD TSN 计数。

每个关联最多缓冲 512 KiB 待发送 DATA，最多 1024 个分片。接收窗口初始为 512 KiB，
已排队的消息也会占用窗口。对端窗口不足时，[窗口探测](https://www.rfc-editor.org/rfc/rfc9260.html#section-6.1)
间隔逐步延长到最多 60 秒。对端继续确认探测时，暂停读取不会触发断线，消息的传输限制仍然生效。
若发送不能一直等待，请设置截止时间。

## 错误、线程与生命周期

所有操作归同一个上下文。等待发送时保持输入存活。在所有依赖任务退出前，保持借用的传输对象地址稳定。
先关闭通道并等待双向流重置，再调用 `sctp_association::stop` 并等待其驱动任务退出。随后关闭 DTLS，
调用 `udp_session::shutdown` 并等待 ICE 任务退出。停止会丢弃待发送数据和未完成的消息。
已交给应用的句柄仍可读完收到的完整消息。两个驱动任务的异常都要处理。对端可能停止响应时为操作设置截止时间。

无效描述和传输选项抛出 `std::invalid_argument`。消息超限在入队前抛出 `std::length_error`。
未协商部分可靠传输时请求该功能会报告 `std::errc::not_supported`。I/O、取消及协议错误通过等待任务传播。
握手失败后应丢弃该连接。

## 限制与默认值

每代远端凭据最多 64 个不同 UDP 候选。mDNS 默认超时 1.5 s，DTLS 握手 10 s。
每个 DTLS 应用数据报最多 1163 字节。SCTP 最多 128 条流、4096 个接收分片、1024 个待发块，
收发各有 512 KiB 的预算。SDP 默认消息上限为 65536 字节。即使相应的 SDP 声明零（无限制），
每个方向的实现上限仍为 256 KiB。
