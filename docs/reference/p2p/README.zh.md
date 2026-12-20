<!-- source-hash: 2c1d29fbbcba -->
# 点对点连接

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::p2p` 让两个应用通过 UDP 或 TCP 连接。带认证的检查用于确认可达性，返回的流和数据报承载明文应用数据。
与浏览器建立 DataChannel 时请用 [WebRTC](../webrtc/README.zh.md)。自行定义协议时，在发送私密数据前加上应用所需的保护。

源码构建启用 `--p2p=y`，包含 `<pace/p2p.hpp>`（`PACE_HAS_P2P`），链接 `pace_p2p` 或导入 `pace.p2p`。
本模块依赖网络和密码学模块，无需启用 HTTP、TLS、DNS，也无需在 PACE 中运行信令服务。

## 速览

| 需求 | 调用 | 结果 |
|:--|:--|:--|
| 对已知对端做一次检查 | `check_pair` | 对端看到的本地地址 |
| 应用自行驱动直连套接字 | `gather`、`connect` | `selected_pair` 和原有的借用套接字 |
| 持续验证对端同意的 UDP 直连 | `gather`、`open_udp` | `udp_session` |
| 本端强制中继 | `allocate_turn`、`open_turn` | `udp_session` |
| 直连优先，预留中继 | `gather`、`allocate_turn`、`with_relay`、`open_ice` | 一条已提名的 `udp_session` |
| 一端有可达的 TCP 监听器 | `dial_tcp` 和 `accept_tcp` | 双方各得到一条明文 `tcp::stream` |

## 类型与函数

每代 ICE 用 `make_credentials()` 生成新的 `credentials`（ufrag 和口令）。`description` 包含凭据和一组
`candidate`，每个候选包含基础标识、地址、类型、可选 ufrag、优先级与端口。通过保密且经过身份认证的信令交换描述。
检查前必须授权目标数值地址，包括经 mDNS 得到的地址。一端使用 `ice_role::controlling`，另一端使用
`ice_role::controlled`。双方同时发起时，最终角色可能改变。

1. 绑定具体的本机地址。`gather` 借用套接字，返回 host 候选和各 STUN 端点观察到的不同 srflx 映射。
   已经发送凭据时可显式传入同一代凭据。STUN 没有回复时仍可使用 host 候选。
2. 需要增量检查时，用对端凭据构造 `remote_candidates`，按引用传给 `connect` 或 `open_udp`。
   候选到达后在同一上下文调用 `add`，最后调用 `finish()`。不支持或重复的候选返回 false。
   操作完成、超时或取消后都不能再向这个对象追加候选。
3. `connect` 检查候选对并执行常规提名。`selected_pair` 包含本地和远端候选、角色、检查次数及重传次数。
   如果保留套接字，可以用 `reply_to_check` 生成对已选对端的认证 STUN 检查的回复。应用负责分流和持续验证同意。
4. 托管接口接管套接字。用任务组启动一次 `udp_session::run()`。`send` 会在实际发送时检查同意状态。
   `receive` 每次返回一个数据报，允许空数据报。关闭且队列排空后返回 `std::nullopt`。
   可查阅 `pair()`、`writable()` 和 `stats()`。`session_stats` 统计同意请求、应答及丢弃的数据报。
5. 重启 ICE 时，**双方**都用新套接字和全新凭据收集候选。先完成新会话提名，再调用
   `co_await session.restart(std::move(next))`。保持同一上下文和最终角色，无需再启动驱动任务。
   切换后重新获取 `pair()`。`matches_generation` 可检查双方凭据。

如果首次探测发出时对端还没有建立 NAT 映射，探测报文可能丢失。在原事务仍等待应答时，首次收到对端经认证的检查，
PACE 会在下一个可发送时刻发起[触发式检查](https://www.rfc-editor.org/rfc/rfc8445.html#section-7.3.1.4)。
这次检查使用新事务并计入 `checks_sent`。原事务的迟到应答仍可验证路径，提名需要单独确认。
重复发送同一事务才计入 `retransmissions`。

### 过滤远端端点

可在 `connect`、`open_udp`、`open_turn` 的超时参数后，或 `open_ice` 的 `ice_options` 后，
传入可选的 `endpoint_policy`。省略时沿用原有 ICE 行为。下面的示例只允许本代信令已授权的规范化 IP 和端口。

```cpp
pace::p2p::endpoint_policy allow = [authorized](const pace::udp::endpoint& peer) {
    return peer.address == authorized.address && peer.port == authorized.port;
};
auto session = co_await pace::p2p::open_udp(
    std::move(socket), local, remote, role, std::chrono::seconds(8), allow);
```

同步回调在所属上下文执行，接收规范化的数值地址、明确的地址族和端口。回调可能执行多次，应快速返回并在同一代内保持决策一致。
策略覆盖信令候选、增量候选、已认证的对端反射请求和 TURN 指示中的实际对端。被拒端点收不到响应和检查，也不会被提名。
只允许已信令端点可能排除合法的新 NAT 映射。信令结束后，如果策略拒绝所有可用候选对，连接会报告
`std::errc::permission_denied`。已放行但不可达的对端仍可能超时。重启时给新会话传入新策略，原会话继续向已选定的对端检查同意状态。

### STUN 与应用共用 UDP 接收循环

如果应用已经在读取套接字，每轮发现或刷新都创建一个 `binding_transaction`，指定与套接字地址族一致的数值服务器地址。
该对象不执行 I/O。用需要测量映射的套接字发送请求，保持对象存活到发送完成。

```cpp
pace::p2p::binding_transaction binding(server);
co_await socket.send_to(pace::as_bytes(binding.request()), binding.server());
// 在已有接收循环中逐个处理完整数据报
if (binding.consume(sender, packet)) {
    update_mapping(*binding.mapped());
} else {
    dispatch_packet(sender, packet);
}
```

`packet` 是指向收到字节的 `std::string_view`。跳过被截断的数据报。每个事务只接收一次来源和事务 ID 都匹配的有效成功响应，
其余包留给应用分发。报文上限为 2048 字节。`pending()` 为真时可在 `expires()` 前重发相同请求。
默认超时 2 秒，可指定 1 毫秒至 60 秒。调用 `cancel()` 后忽略迟到的响应。
每次刷新在**同一套接字**上新建事务，获得新的事务 ID。公共 STUN 只能观测映射，不能认证对端身份。

### TURN/UDP

为中继单独绑定一个 IPv4 套接字。`turn_server` 需要经授权的数值端点及长期用户名和口令。这些凭据仅供本端使用。
`allocate_turn` 返回只能移动的 `turn_allocation`。强制中继时发送 `local()`。自动选路时发送
`with_relay(direct, allocation)` 返回的**一份**描述，把这份描述和两条路径一同交给 `open_ice`。两端可独立选择。
控制方优先检查直连，选出一个有效候选对进行提名，被控方遵从提名。`ice_options` 默认给直连 500 ms 的优先时间，
包括这段时间在内的检查总超时为 8 s。备用中继需要预先分配。分配失败时应用仍可选择发送直连描述。
提名后会释放未用的中继。运行中换路需要重启 ICE。

如果重启时要主动把仍可用的 srflx 路径换成中继，**先**调用 `allocation.prefer_for_restart()`，
然后再复制或发送 `allocation.local()`。它把这次分配的中继[类型偏好值](https://www.rfc-editor.org/rfc/rfc8445.html#section-5.1.2.1)
从 0 提高到 105，高于 srflx 的 100，低于 prflx 的 110 和 host 的 126。最终仍由控制方提名。
用 `with_relay` 添加备用路径时保留默认值。重复调用的结果相同。对已经释放或移走的分配调用会抛出 `std::logic_error`。

权限按 IP 生效，ICE 进一步锁定选定端口。`run()` 刷新所选中继的分配和权限。未使用的分配调用 `release()`，
托管会话用 `shutdown()` 尝试主动删除。`run()` 失败或取消时也会尝试删除分配。
`restart()` 拒绝切换时仍会接管传入的新会话，并在同一上下文上释放其新中继，原路径继续工作。
每次删除只尝试发送一次，限时 250 毫秒。删除报文丢失时由服务端到期回收。
`close()` 立即关闭。本版通过 UDP 使用外部 TURN 服务的 Send 和 Data 指示，
尚未实现经 TCP 或 TLS 连接 TURN 服务、IPv6 中继或 TCP 中继分配。

### TCP 直连

先交换全新凭据。`accept_tcp` 在借用的监听器上接受一条连接并认证。`dial_tcp` 连接经授权且可达的监听端点。
只有初始检查带帧边界。提名后由应用自行选择分帧和加密方式。握手失败后监听器仍可继续接受连接。
该路径要求至少有一个方向可达，例如一端做了端口转发。暂不支持同时主动打开或浏览器 ICE-TCP。

## 错误、线程与生命周期

非法地址、角色和凭据代际会抛出 `std::invalid_argument`。注意候选数量超限时的 `std::length_error`，
以及截止时间到达、取消、对端撤回同意或 I/O 失败时的 `std::system_error`。参见[错误](../errors.zh.md)。
同一会话归一个 `io_context` 所有，每个套接字只允许一个读取者。候选源、借用的套接字及缓冲区应存活到操作结束。
在驱动任务和所有 I/O 退出前保持托管会话地址稳定。不能让两个任务各自从同一套接字读取 STUN 和应用数据。

## 限制与默认值

单个 UDP 组件，最多 8 台 STUN 服务器，每份描述最多 64 个候选，每个基础地址最多检查 64 个候选对。
默认收集超时 2 s，单次检查 3 s，提名 8 s。同意检查每隔 4–6 s 随机发起。连续 30 s 无匹配回复或收到经认证的拒绝时停发。
接收队列最多容纳 32 个数据报，队满时丢弃新包。STUN 帧由协议保留。
