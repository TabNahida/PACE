<!-- source-hash: 827d08e302a1 -->
# QUIC

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::quic` 提供 QUIC 连接及其相互独立、可多路复用的流，由 TLS 1.3 保护，客户端默认验证对端。

| 头文件 | 包 config |
|:--|:--|
| `<pace/quic.hpp>` | `quic = true`（`http3 = true` 也会启用） |

PACE 在 UDP 套接字上实现 QUIC v1 和 v2，接受数字 IPv4 和 IPv6 端点。启用 QUIC 会自动构建 PACE TLS 1.3，
并使用选定的密码学提供方。构建定义 `PACE_HAS_QUIC`，C++ 命名模块是 `pace.quic`。[DNS 解析](../dns/README.zh.md)

## 原生传输

接收端直接扩展连续的 ACK 区间。乱序包仍可合并相邻区间，重复包号在 ECN 反馈中只计一次。
每条流直接持有首个可读片段的缓冲区，第二个片段需要等待时才分配接收队列。

用 [`tls::config`](../tls/README.zh.md) 配置证书、信任根、ALPN、ECH、票据和早期数据。
两端须启用早期数据。客户端可用 `connection::connect_early(peer, name, request)`（请求为 `std::span<const std::byte>`，
在调用返回前复制；`connect_early_batch` 接受 `std::vector<std::vector<std::byte>>`）发送可安全重放的首个请求，服务端可用
`stream::received_early_data()` 判断是否收到了早期数据。多次连接共用 `quic::transport_options` 可复用地址验证令牌。
`transport_options::set_versions({0x6b3343cf, 1})` 优先选择 v2，也允许 v1。
使用 `set_versions({0x6b3343cf, 1}, 1)` 可用 v1 发送首个 Initial，同时向服务端声明优先协商 v2。
服务端调用 `transport_options::require_retry(true)` 后，仅在验证地址后分配连接状态。握手后可用 `negotiated_version()` 读取线上版本。
`update_keys()` 要求握手已确认，且对端已确认当前发送密钥保护的包。可等待传输事件，直到 `can_update_keys()` 返回 true 后更新密钥。`rotate_connection_id()` 使用对端提供的备用连接 ID。
上述两个操作在前提不满足时抛出 `std::logic_error`。

`basic_endpoint<Policies>` 拥有监听套接字，每个已接受的 `basic_connection<Policies>` 拥有独立的拥塞控制器。
别名 `listener` 和 `connection` 使用 `default_policies`，其实例位于 `pace_quic` 库中。
自定义策略需要包含 `pace/quic/engine_impl.hpp`。

```cpp
#include <pace/quic/engine_impl.hpp>

struct policies : pace::quic::default_policies
{
    using congestion_control = pace::quic::cc::select<pace::quic::cc::cubic, pace::quic::cc::bbr_v1>;
};

void authenticated(pace::quic::basic_connection<policies>& connection)
{
    connection.congestion().use<pace::quic::cc::bbr_v1>();
}
```

默认策略为 CUBIC、恒等包变换、PACE UDP 套接字、随机定长 CID、地址验证与最小 RTT 多路径调度，并关闭跟踪。
自定义拥塞控制器满足 `cc::controller`。回调的 `cc::sample` 包含字节数、发送与反馈时间、RTT、以字节每秒计的交付速率、ECN 计数和应用受限标志。
`congestion_window()` 返回字节数，`pacing_rate()` 返回字节每秒。主路径有多个 1-RTT 帧排队时，
节奏控制可积累最多 12,000 字节的发送额度。每条路径最多有 12,000 字节已保护的 1-RTT 数据等待 UDP 发送，
其中包括正在进行的写入。普通数据包连同搭载的 ACK 必须满足当前拥塞窗口。使用 PACE UDP 套接字或
`io::injected::share` 时，PACE 在提交写入前复查窗口，等待套接字可写后也会复查。如果拥塞窗口或 MTU 在排队期间缩小，传输层释放该包占用的在途额度，并将可靠帧重新
排队。仅含 ACK 的包和 PTO 恢复选中的探测包可以超出窗口。探测包暂时无法入队时，恢复逻辑保留已选中的探测内容，
并在探测包入队后才增加 PTO 退避次数。可选用 `cc::new_reno`。在确定性的传输测试中，`testing::simulator::send` 传入逻辑时间、拥有所有权的包及可选传输延迟。传入 `std::nullopt` 会丢包；
`receive(now)` 按到达顺序取出已到期的包。

如果 ACK 确认的包仍在等待提交给 UDP，或已明确被本地拒绝，连接将以协议错误关闭。
已经提交的包即使尚未收到本地写入完成通知，也可以被对端确认。

客户端可在 TLS 配置后传入包变换对象，服务端可在 TLS 配置和 CID 生成器后传入。使用应用持有的 UDP
套接字时，在端口适配器后传入。每个新绑定的套接字复制这份配置。多个端口需要共用可变状态时，
由策略保存共享状态。`encode` 和 `decode` 均可改变 UDP 载荷长度，返回 false 会丢弃该包。

原生连接分别协商两个方向的 RFC 9221 DATAGRAM。在连接或监听前，用
`transport_options::set_max_datagram_frame_size(n)` 设置可接收的帧大小（含帧头，默认 65,527 字节，0 表示关闭接收）。
连接建立后，`max_datagram_size()` 返回可发送的最大载荷。`send_datagram(bytes)` 将一条消息入队，
`co_await receive_datagram()` 返回一条拥有独立缓冲区的消息。发送遵循拥塞控制和速率限制，丢失后不重传。
每个方向最多排队 128 条。发送队列满时报告 `no_buffer_space`，接收队列满时丢弃新消息。
发送超长消息抛出 `std::length_error`，对端关闭接收时报告 `operation_not_supported`。

`connection::statistics()` 返回 RTT、拥塞窗口、在途字节数、发送速率（字节/秒）、已发送和已验证接收的受保护包数与字节数，以及判定丢失的包数。

### 与应用共用 UDP 套接字

将端点的 `packet_io` 策略设为 `pace::quic::io::injected`，并传入
`pace::quic::io::injected::share(socket)` 作为端口适配器。应用持有已绑定的套接字，并在所属上下文上执行接收循环。
应用对完整的数据报分类，通过 `inject()` 将 QUIC 数据报交给端点。在该套接字上调用 `send_to()`、`send()` 或
`send_batch()` 时，应用与 QUIC 共用同一个发送许可。写入正在进行时，双方都会等待，包括等待套接字可写的情况。

端点和未完成操作结束前，保持套接字存活且地址不变。自行提供 `injected::send` 回调时，应用应协调回调与同一底层
传输上的其他发送方。[QUIC 教程中的端口共享示例](../../tutorial/13-quic-and-http3.zh.md#共用-udp-端口)

### 连接迁移与 NAT rebinding

原生客户端可以在流保持打开时更换本地 UDP 端点。传入本地 IP 地址，端口填零可让系统分配可用端口。

```cpp
co_await connection.rebind({"127.0.0.1", 0});
auto bound = connection.local_endpoint();
```

如果另一个 IP 地址或端口也能到达同一台 QUIC 服务端，可用
`co_await connection.migrate(bound, alternate_peer)` 探测该端点。两个接口都会等待握手确认。
如果对端使用连接 ID，还会等待可用的新 CID。可选超时参数默认五秒，包含这段等待时间。
验证期间，客户端继续通过旧路径通信。超时会报告 `std::errc::timed_out`，旧路径仍可使用。
切换成功后，可通过 `local_endpoint()` 和 `peer_endpoint()` 查询当前端点。

当服务端观察到客户端 UDP 地址变化时，会自动验证新路径，包括 NAT 更换外部端口的情况。
服务端可在监听前调用 `disable_active_migration()`。此时原生客户端显式迁移会得到
`operation_not_supported`，使用原 CID 的 NAT 端口变化仍可完成验证。IP 地址改变时会重置 RTT 和
拥塞控制估计值，仅端口改变时保留这些估计值。

服务端在构建并保护好数据包之后，才扣减候选路径的防放大额度。如果数据包准备失败，剩余额度仍可用于发送连接关闭帧。

启用 qlog 后，`quic:tuple_assigned` 记录本地和远端地址，
`quic:migration_state_updated` 通过对应的元组 ID 记录探测、验证、完成或放弃。
可以用 PATH_CHALLENGE 和 PATH_RESPONSE 帧中相同的八字节 `data` 值匹配一次探测及其响应。

### 多路径协商与验证

在客户端和服务端的传输选项上分别调用 `set_initial_max_path_id(2)`，即可在握手中允许路径 0、1、2。
默认值是 `std::nullopt`。只有一端启用时，连接使用普通单路径 QUIC。设为 0 可以协商扩展并只启用路径 0；
握手后任一端都可以调用 `connection.increase_max_path_id(n)` 提高本端公布的上限。PACE 的本地上限可设为 0 至 8，
恢复会话时也会重新协商。

```cpp
if (connection.multipath_negotiated())
{
    auto id = co_await connection.add_path({"127.0.0.1", 0}, connection.peer_endpoint());
    auto paths = connection.validated_paths(); // 包含路径 0 和新路径 ID。
}
```

额外路径由客户端发起。`add_path` 等待握手确认、双方为同一路径 ID 发放 CID、对端确认收到客户端 CID，以及对端对填充探测包的匹配响应。
默认超时为五秒。服务端独立验证返回路径，并按新路径的收包字节数限制验证前的发送量。
不同路径可以共用 UDP 四元组，每条路径都有独立的 CID、1-RTT 包号空间和 nonce。
探测失败会消耗该路径 ID，可用 ID 耗尽时返回 `no_space_on_device`。

可用 `add_path(local, peer, index)` 把新路径的 UDP 套接字绑定到指定的操作系统网卡索引。绑定失败会返回套接字错误。
路径策略可用 `initially_backup(id, local, peer)` 决定新增路径通过验证时是否通告为备用，用
`abandon_after_pto(id, consecutive)` 决定在有可用替代路径时何时退役失联路径。默认将新路径通告为可用，
连续三次探测超时后退役。每路径统计包含本端和对端分别通告的主备状态。

### 数据调度与故障切换

默认策略 `sched::min_rtt` 在当前可发送的可用路径中，选择平滑 RTT 最小的一条发送 STREAM、DATAGRAM 和已排队的 1-RTT 控制帧。
每条路径独立维护包号、RTT、拥塞窗口、发送节奏和丢包定时器。首次 RTT 取自验证挑战的匹配响应。
验证成功后，PACE 在收包路径上返回 PATH_ACK。跨路径 ACK 可以确认交付，只有同路径 ACK 才更新 RTT。
每个本地 UDP 绑定有独立的发送队列和写入器。一个绑定的写入挂起时，其他绑定仍可发送。更换绑定后，待发送包仍使用
入队时选定的套接字。客户端首次成功写入 Handshake 包并丢弃 Initial 密钥后，队列中剩余的 Initial 包一并失效。

两端可以各自选择调度器。若两个方向都使用主备调度，可为客户端和监听器指定同一策略。

```cpp
struct standby : pace::quic::default_policies
{
    using scheduler = pace::quic::sched::primary_backup;
};
using client_type = pace::quic::basic_connection<standby>;
using listener_type = pace::quic::basic_endpoint<standby>;
```

`primary_backup` 使用可用路径中最小的 ID，初始为路径 0。当该路径受发送节奏或拥塞窗口限制时会等待。
两种策略都优先使用对端标记为可用的路径。`connection.set_path_backup(id, true)` 请求**对端**将路径作为备用，
传入 `false` 可重新通告为可用。自定义调度器接收非空的 `std::span<const sched::path_candidate>`，返回候选路径 ID。

已有其他已验证路径时，连续三次探测超时且未收到确认、本地套接字故障或对端发来 PATH_ABANDON 都可触发切换。
尚未确认的可靠帧会在存活路径上重传，已发出的 DATAGRAM 不重传。可用 `validated_paths()` 查询存活路径。
统计中的包数和字节数覆盖整条连接，RTT、拥塞指标和 `path_mtu` 对应当前选择的发送路径。
每条已验证路径独立探测 MTU 和验证 ECN。发送或故障切换后重传 STREAM 时，按所选路径的 MTU 分段。
调度 DATAGRAM 时只考虑能容纳完整帧的路径。如果排队期间所有可用路径的 MTU 都降到帧大小以下，发送端会丢弃该数据报。

连接建立后，在所属 IO 上下文调用 `connection.statistics(path_id)`，可取得
`std::optional<pace::quic::path_statistics>` 快照。遍历 `validated_paths()` 可查询每条路径，单路径连接使用 ID 0。
未知、验证中或已退役的 ID 返回 `std::nullopt`。快照包含平滑、最小和最近 RTT（微秒）、拥塞窗口和在途字节数、
发送速率（字节/秒）、路径 MTU（UDP 载荷字节数）以及 ECN 状态。尚无 RTT 样本时，`min_rtt` 为零。
`ecn` 的类型是 `pace::quic::ecn_state`，取值为 `idle`、`testing`、`unknown`、`capable` 或 `failed`。

快照中的 `packets_sent`、`packets_received`、`bytes_sent`、`bytes_received` 和 `packets_lost`
按路径 ID 累计。发送端在完成包保护时计数，接收端在通过认证和包头检查后计数，重复到达的有效包也计入。
字节数包含 QUIC 包头和认证标签。握手流量计入路径 0，纯 ACK、路径探测和重传均计入实际收发路径。
跨路径 ACK 触发丢包判定时，丢包数归入原发送路径。连接总数包含已退役路径的历史流量。

多路径协商完成后，`quic:recovery_metrics_updated` 按 `data.path_id` 和地址元组记录 RTT（毫秒）、
拥塞窗口、在途字节数、发送速率（比特/秒）及 PTO 计数。事件也携带上述五个累计计数。仅流量发生变化时，传输层会合并发布计数快照。
连接日志关闭前会补齐最后的变化。`quic:congestion_state_updated` 记录同一路径
拥塞控制器的前后状态。自定义控制器可通过 `state_name` 提供状态名。

启用 qlog 后，`pace:path_selected` 记录调度的 1-RTT 包号、路径 ID、策略、平滑 RTT（微秒）及地址元组。
`pace:path_switched` 记录切换前后的路径 ID 和原因。`pace:path_state_updated` 记录路径 0 上的协商，以及额外路径的验证开始、成功和放弃。
可用包头的 `path_id`、事件的 `tuple` 及 `path_ack` 的路径 ID 对照两端记录。trace 同时声明 IETF QUIC
事件 schema 和 PACE 多路径扩展。[PACE 多路径 CDDL](multipath.cddl) · [RFC 10069](https://www.rfc-editor.org/rfc/rfc10069.html)

### 路径 MTU 探测

握手确认后，原生传输层在每条已验证路径上发送加密的 PING，用 PADDING 填充到指定的 UDP 载荷大小。
只有在该路径的包号空间内覆盖探测包号的 ACK 才能确认这个大小。`connection.statistics().path_mtu` 返回当前路径的
UDP 载荷上限，单位为字节，不含 IP 和 UDP 头。`connection.max_datagram_size()` 以可用路径中最大的 MTU 为基础，扣除 QUIC
封装开销，并受对端 DATAGRAM 帧上限约束。在连接或监听前调用
`transport_options::set_max_datagram_frame_size(n)` 可调整接收帧上限。

每条新路径从 1200 字节开始探测。首次增大探测报文时，UDP 载荷目标为 1252 字节，以预留 CONNECT-UDP 的开销。
IPv4 的搜索上限为 1472 字节，IPv6 为 1452 字节，对端声明的
UDP 载荷上限更小时取较小值。同一尺寸连续三次探测失败后会缩小搜索范围。结果低于上限时，
十分钟后重新尝试增大。大数据包连续丢失时回退到 1200 字节并重新探测，可靠流数据按新上限重新分段，
排队中的超长 DATAGRAM 会被丢弃。单独丢失探测包不会缩小拥塞窗口。使用自定义包变换或套接字无法禁止
IP 分片时，保持 1200 字节上限。

qlog 的 `quic:mtu_updated` 通过元组标识路径，并记录新估计值、已有的旧估计值和搜索完成标记
`done`。多路径连接还记录 `data.path_id`，可区分共享地址元组的路径。探测包的发送和丢失事件带有 `is_mtu_probe_packet` 标记。
参见 [RFC 8899](https://www.rfc-editor.org/rfc/rfc8899.html) 和
[QUIC 路径 MTU 探测](https://www.rfc-editor.org/rfc/rfc9000.html#section-14.3)。

### 显式拥塞通知（ECN）

原生后端会在每条活动的 IPv4 或 IPv6 路径上，用 ECT(0) 标记需要对端确认的普通 1-RTT 包。
试探最多标记十个包，最长持续三个探测超时周期（PTO）。握手确认前的试探时限也计入对端的最大 ACK 延迟。
纯 ACK、路径验证包、MTU 探测包和 PTO 探测包保持未标记。接收端按包号空间分别累计 ECT(0)、ECT(1) 和 CE，并通过 ACK_ECN 回报。
同一 UDP 数据报中合并的多个 QUIC 包分别计数，重复包只计一次。

当 ACK 推进最大确认包号且计数通过校验时，路径进入可用状态。经过验证的 CE 计数增加时会通知被确认路径的拥塞控制器。PATH_ACK 可以从另一条路径返回。
自定义控制器可实现 `on_ecn_ce(const cc::sample&)` 单独处理 CE。沿用原接口的控制器通过
`on_loss` 接收拥塞信号，此时丢失字节数为零。反馈异常或路径持续丢弃带标记的包时，发送端会停用标记。
已有流继续传输，接收端仍回报对端发来的标记。主动迁移或 NAT 换端口后，新路径会重新验证。

启用 qlog 后，`quic:ecn_state_updated` 按地址元组记录新状态、已有的旧状态和触发原因。多路径连接还记录 `data.path_id`。
试探额度耗尽时会进入 `unknown` 等待反馈。通过验证后进入 `capable`，停用时的 `failed` 事件说明原因。
收发包的 ACK 帧记录中可查看 `ect0`、`ect1` 和 `ce` 三个计数。
参见 [RFC 9000 第 13.4 节](https://www.rfc-editor.org/rfc/rfc9000.html#section-13.4)。

### 可路由连接 ID

同一服务器 ID 和配置下的各个工作线程共享一个签发器，每次签发使用新的 nonce。负载均衡器配置相同的轮换编号、
服务器 ID 长度、nonce 长度及可选的 16 字节 AES 密钥。将完整的目的 CID 传给 `config.decode(cid)`，
再用返回的服务器 ID 查路由表。编号不匹配或长度无效时返回 `std::nullopt`。客户端可以自行选择首个目的 CID，
因此路由器还需要为未知服务器 ID 提供回退路由。[QUIC-LB 草案第 22 版](https://datatracker.ietf.org/doc/html/draft-ietf-quic-load-balancers-22)

```cpp
#include <pace/quic/engine_impl.hpp>
#include <pace/quic/load_balancer.hpp>

struct routed : pace::quic::default_policies
{
    using connection_id = pace::quic::cid::quic_lb;
};

pace::quic::basic_endpoint<routed> listen_routed(
    pace::io_context& io, const pace::tls::config& tls, pace::udp::endpoint local,
    pace::quic::cid::quic_lb issuer)
{
    return {io, local, tls, issuer};
}
```

可用 `pace::quic::cid::quic_lb issuer({0, 3, 8, key}, {std::byte{0}, std::byte{0}, std::byte{7}});` 指定路由配置和服务器 ID。
轮换时先在负载均衡器安装新配置，再调用 `issuer.rotate(next, server_id)`。共享该签发器的监听器随后用新编号签发 CID。
仍有连接使用旧 CID 时，负载均衡器要保留旧配置。在线轮换保持 CID 总长度，加密模式使用新密钥。nonce 空间耗尽后，签发器使用保留编号 7 生成随机 CID，由负载均衡器执行回退路由。进程重启后创建新的签发器时，应使用新的密钥和编号。
需要跨重启沿用同一配置时，可从持久化存储分配唯一 nonce，交给 `lb_config::encode(server_id, nonce)`。明文模式要求 nonce 之间无法关联。

### qlog

在原生客户端或监听器的策略中选择 `trace::qlog`，每条连接会生成一份 RFC 7464 JSON 文本序列。
两端日志的 `group_id` 都是原始目的 CID，可用于关联同一条连接。使用文件输出时，先创建目标目录。

```cpp
#include <pace/quic/engine_impl.hpp>

struct traced : pace::quic::default_policies
{
    using trace = pace::quic::trace::qlog;
};

pace::quic::basic_endpoint<traced> listen_traced(
    pace::io_context& io, pace::udp::endpoint bind, const pace::tls::config& server)
{
    pace::quic::transport_options options;
    options.set_qlog(pace::quic::trace::qlog::directory("traces"));
    return {io, bind, server, options};
}
```

客户端使用 `basic_connection<traced>`，输出配置与监听器相同。选用 qlog 策略后，省略 `set_qlog` 即从
`QLOGDIR` 读取目录；未设置或值为空时关闭输出。默认策略为 `trace::none`。请在创建连接前配置上下文。

使用回调时，向 `trace::qlog(factory)` 传入工厂函数。每条连接调用一次工厂函数，参数是建议文件名。
工厂返回的写入函数每次收到一条完整记录，类型为 `std::string_view`，仅在调用期间有效。
使用内存时，向 `trace::qlog::streams(factory)` 传入工厂，按文件名创建并保存各自的
`std::shared_ptr<std::ostringstream>`。回调在连接的 IO 上下文中同步执行。
工厂返回空写入函数可以跳过这条连接。写入函数抛出异常后，该连接停止输出日志。

日志记录连接建立与关闭、地址元组、发包、收包、丢弃和丢失，还包含帧头、传输参数、RTT、拥塞指标、
拥塞控制器的状态变化和 TLS 密钥代际。包记录保留长度和帧元数据，省略载荷字节、流量密钥和令牌内容。
目前传输层支持一条活动路径。

原生格式使用 [qlog 主 schema 第 15 版](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-main-schema-15.html)
和 [QUIC 事件第 14 版](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-quic-events-14.html)。
对于使用 0.3 导入器的 qvis 版本，在仓库根目录执行以下命令，然后用 qvis 打开 `view.sqlog`。

```sh
python3 scripts/qlog_to_qvis.py connection.sqlog > view.sqlog
```

## 概要

```cpp
#include <pace/quic.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <iostream>
#include <string>

pace::task<std::string> read_to_fin(pace::quic::stream& stream)
{
    std::array<char, 4096> buffer{};
    std::string bytes;
    while (auto count = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        bytes.append(buffer.data(), count);
    }
    co_return bytes;
}

pace::task<void> echo_once(pace::quic::listener& listener)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    co_await pace::write(stream, "echo: " + co_await read_to_fin(stream));
    stream.finish_write();
    co_await stream.drain();
}

pace::task<void> ask(pace::quic::listener& listener, const pace::tls::config& client_config)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto server = group.spawn(echo_once(listener));
            auto connection = co_await pace::quic::connect(client_config, listener.local_endpoint(), "localhost");
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes("hello"));
            stream.finish_write(); // FIN on our direction; the reply still arrives.
            std::cout << co_await read_to_fin(stream) << '\n';
            co_await std::move(server); // Keep the connection open until the server has its acknowledgement.
        }
    );
}

int main()
{
    pace::tls::config server_config;
    server_config.identity = pace::crypto::credentials::from_pem_files("localhost.pem", "localhost-key.pem");
    server_config.alpn = {"example"};

    pace::tls::config client_config;
    client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("ca.pem");
    client_config.alpn = {"example"};

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
            co_await ask(listener, client_config);
        }
    );
}
```

## 类型

### `stream_type`

`stream_type::bidirectional` 和 `stream_type::unidirectional` 指定 `connection::open_stream()` 打开的流的方向。

### 配置

`tls::config` 用于客户端和服务端。服务端可用 `crypto::credentials::from_pem_files(chain, key)` 加载 PEM 证书链
与未加密私钥；私钥必须与叶证书匹配。客户端默认使用系统信任库，可用
`crypto::trust_store::system_default()->with_roots_from_pem_file(path)` 添加信任根。

使用双向 TLS 时，在客户端设置 `identity` 或 `select_client_identity`，在服务端设置 `require_client_certificate`
并配置客户端验证策略。[客户端证书](../tls/README.zh.md#客户端证书)

`tls::config::alpn` 为空时使用 `{"pace-quic"}`。每个标识符占 1–255 字节，编码后的列表最多 65535 字节。
服务端按自己的顺序选择第一个客户端也提供的协议；没有交集时握手失败。`connection::selected_protocol()` 返回协商结果。

`quic::transport_options` 设置版本、空闲超时、Retry、迁移和多路径、DATAGRAM 接收上限和 qlog。连接和监听器构造时复制配置，
传输选项的副本共享地址验证令牌缓存。

### `connection`

```cpp
class connection
{
public:
    connection(io_context& io, const tls::config& config, const transport_options& options = {});
    connection(connection&&) noexcept;
    connection& operator=(connection&&) noexcept;
    ~connection();

    task<void> connect(udp::endpoint peer, std::string expected_name,
                       std::chrono::milliseconds timeout = std::chrono::seconds(10));
    task<stream> open_stream(stream_type type = stream_type::bidirectional);
    task<stream> accept_stream();
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    const crypto::certificate_chain& peer_certificates() const noexcept;
    bool is_open() const noexcept;
    void close(std::uint64_t application_error = 0) noexcept;
};
```

客户端连接，或由 `listener::accept()` 返回的连接。只能移动。

`peer_certificates()` 在认证完成后返回对端的 DER 证书链，叶证书在前。证书链归连接所有。

- `connection(io, config)` 在 `io` 上创建一个尚未连接的客户端，绑定到临时 UDP 端口。`config` 必须是客户端
  TLS 配置。
- `connect(peer, expected_name, timeout)` 与 `peer` 完成握手，并按 `expected_name` 验证服务端证书；该名称与
  网络地址无关。DNS 名称同时作为 SNI 发送，并须匹配证书的 DNS 主题备用名称；IPv4 或 IPv6 字面量须匹配 IP
  主题备用名称。空名称、含 NUL 的名称和端口 0 会被拒绝。`timeout` 限制握手时长；非正值只允许立即尝试一次。
  `connect()` 失败后连接即被关闭。
- `open_stream(type)` 打开一个流，在达到对端的流数量上限时等待。打开流本身不发送任何数据：对端在收到它的
  第一批数据或 FIN 时才看到这个流。
- `accept_stream()` 等待对端打开的下一个流。流在其第一批数据或 FIN 到达时才可见；不同流的到达顺序不构成
  顺序保证。
- `selected_protocol()` 返回协商出的 ALPN 协议；握手完成前返回空字符串。
- `close()` 之后、连接失败之后以及所属 context 停止之后，`is_open()` 为 false。
- `close(application_error)` 立即尽力发送带 `application_error` 的 CONNECTION_CLOSE。它丢弃尚未确认的输出，
  使该连接的所有流失效并唤醒它们挂起的操作。没有优雅排空。关闭一个已接受的连接不影响同一监听器上的其他连接。

### `stream`

```cpp
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    ~stream();

    std::uint64_t id() const noexcept;
    bool is_unidirectional() const noexcept;
    bool is_local() const noexcept;
    io_context& context() const noexcept;
    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    task<void> drain();
    void close() noexcept;
    void finish_write();
    void reset(std::uint64_t application_error = 0) noexcept;
};
```

连接中的一个流。只能移动。流句柄会让其连接的状态保持存活。`quic::stream` 是一个
[`pace::byte_stream`](../net/README.zh.md#byte_stream)：它以 `std::byte` span 读写（文本经过
[`pace::as_bytes` 和 `pace::as_writable_bytes`](../net/README.zh.md#as_bytesas_writable_bytes-与-as_string_view)），
`tls::stream` 也可以运行在双向的 `quic::stream` 之上。

- `id()` 是 QUIC 流 ID；`is_unidirectional()` 和 `is_local()`（由本端打开）由它推导。`context()` 是所属的
  `io_context`。
- `read_some(buffer)` 等待至少一个字节并返回读到的字节数。只有在对端 FIN 时，或缓冲区为空时立即返回 0。流被
  重置或连接失败是错误，而不是返回 0。
- `write_all(bytes)` 在传输层接受了全部字节后完成，必要时施加流量控制背压。这并不表示对端已收到或确认。字节
  是借用的：在任务完成前保持其有效。
- `shutdown_write()` 是 `pace::byte_stream` 所要求形式的 `finish_write()`：排入 FIN 并立即完成。
- `close()` 是 `pace::byte_stream` 所要求形式的 `reset()`（应用错误码为 0）：立即放弃两个方向，并唤醒挂起的操作。
- `drain()` 等待对端确认已排队的流数据。FIN 单独跟踪。
- `finish_write()` 在发送方向上排入 FIN，接收方向仍可使用。
- `reset(application_error)` 以 `application_error` 放弃该流，并唤醒其挂起的操作。即使对端已经发送 FIN 且应用仍保留
  流句柄，也会立即丢弃未读数据，并返还这些数据占用的连接流控额度。

读取单向流的只发送端、写入其只接收端以及在 `finish_write()` 之后写入都是错误。

`reset(application_error)` 可在流的两个方向发送应用错误码。

### `listener`

```cpp
class listener
{
public:
    listener(io_context& io, udp::endpoint local, const tls::config& config, const transport_options& options = {});
    ~listener();

    task<connection> accept(std::chrono::milliseconds handshake_timeout = std::chrono::seconds(10));
    udp::endpoint local_endpoint() const;
    io_context& context() const noexcept;
    bool is_open() const noexcept;
    void close() noexcept;
};
```

接受 QUIC 连接的已绑定 UDP 套接字。不可复制，也不可移动。

- `listener(io, local, config)` 立即绑定 `local` 并开始接收。`config` 必须提供服务端证书。IPv6 端点
  以仅 IPv6 方式绑定。
- `accept(handshake_timeout)` 从接受队列取出下一个连接并完成其握手。超时从连接离开队列时开始计时，不限制等待
  新对端的时间。握手失败（证书、ALPN 或截止时间）会抛出异常，但只要 `is_open()` 为 true，监听器就继续接受连接。
- `local_endpoint()` 返回绑定的地址；端口为 0 时返回系统选定的端口。
- `close()` 之后、引擎失败之后以及所属 context 停止之后，`is_open()` 为 false。
- `close()` 取消挂起的 `accept()`，并使该监听器上接受的所有连接失效。析构函数会调用它。

## 函数

```cpp
listener listen(io_context& io, udp::endpoint local, const tls::config& configuration,
                const transport_options& options = {});
listener listen(udp::endpoint local, const tls::config& configuration,
                const transport_options& options = {});
```

绑定一个监听器，与 `listener` 构造函数完全相同。第二种形式使用当前 context，必须在运行中的 `io_context` 内调用。

```cpp
task<connection> connect(io_context& io, tls::config configuration, udp::endpoint peer,
                         std::string expected_name,
                         std::chrono::milliseconds timeout = std::chrono::seconds(10),
                         transport_options options = {});
task<connection> connect(tls::config configuration, udp::endpoint peer, std::string expected_name,
                         std::chrono::milliseconds timeout = std::chrono::seconds(10),
                         transport_options options = {});
```

创建客户端 `connection` 并完成 `connection::connect()`。任务持有配置的副本。超时只限制握手。
第二种形式使用当前 context。

[`<pace/net/stream_io.hpp>`](../net/README.zh.md#函数) 中的流辅助函数（`pace::write`、`pace::read_exact`）同样接受
`quic::stream`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 无效参数：非法的 ALPN 标识符或过大的 ALPN 列表、空的或含 NUL 的名称、端口 0、流类型 | `std::invalid_argument` |
| 同类操作重叠、从其他 context 调用、握手前操作、流方向错误、FIN 之后写入 | `std::logic_error` |
| 握手截止时间到达 | `std::system_error`，`std::errc::timed_out` |
| 连接、监听器或 context 已关闭或停止；取消 | `std::system_error`，`std::errc::operation_canceled` |
| 对端关闭连接、空闲超时 | `std::system_error`，`std::errc::connection_aborted` |
| TLS 或 QUIC 失败：证书不受信或不匹配、没有共同 ALPN或协议违规 | `std::system_error`，`std::errc::protocol_error` |
| UDP 套接字失败 | 带系统错误码的 `std::system_error` |

共享 UDP 引擎内部的失败会关闭该引擎，并报告给其上的每个操作。服务端应在 `accept()` 和每个连接的处理周围捕获
单个对端的错误，以免一个对端影响无关的任务。

## 线程与并发

- 所有成员都在运行所属 `io_context` 的线程上执行；从其他地方调用会抛出
  `std::logic_error`。句柄的构造和析构也应在该线程上进行，或在 context 未运行时进行。
- 每个流同时最多有一个读和一个写。每个连接同时最多有一个 `connect()`、一个打开和一个接受操作。每个监听器同时
  最多一个 `accept()`。同类的第二个操作会抛出 `std::logic_error`。
- 不同的流相互独立地并发推进。一个监听器的所有连接以及一个连接的所有流共享同一个 UDP 套接字。
- QUIC 使用 PACE UDP 和可取消的 `io_context` 定时器。在 Linux 上，原生 UDP 端口使用
  `sendmmsg` 和 `recvmmsg` 批量收发，并尝试启用 UDP 分段和合并。分段只用于等长、对端、源地址与 ECN 标记
  相同且不超过当前路径 MTU 的数据包。如果排队期间路径 MTU 降低，超长数据包由丢包恢复重新组包。
  PMTU 探测包单独发送。可以设置 `PACE_QUIC_UDP=mmsg` 仅使用批处理，
  或设置 `PACE_QUIC_UDP=single` 逐条收发。
  库回调通过 context 队列调度应用代码的后续执行。
- 切换路由时，取消旧路由上尚未提交的数据包，将可靠帧重新入队，并按新路由的队列容量调度发送。
  候选路径启用后，其尚未提交的可靠数据会重新组包。只要原 UDP 绑定仍然打开，待发的路径验证响应仍使用原来的
  地址和端口。丢包恢复跳过尚未提交的包。如果更新的包已获确认，则在提交时重新检查丢包期限。
- Initial CRYPTO 分片和单独发送的 ACK 连同 Retry token 一起限制在 1,200 字节的 UDP 载荷内。
  单独发送的 ACK 会按需省略最早的区间。最小数据报反复被本地以过大为由拒绝时，握手失败。
  版本协商重启握手时，丢弃上一次握手延后的 PTO 探测。
- 路径 MTU 探测在写入器提交探测包时才计为一次尝试。明确的本地包长错误会立即缩小搜索范围；因拥塞窗口
  缩小而无法提交的探测包交回调度器。QUIC 只保留有限数量的近期本地包号缺口，并使用已知的包号范围判断是否达到丢包包数阈值。
  ACK 涉及已裁剪的历史时，仍可结算能核实的发送记录。ECN 验证要求该 ACK 的所有区间都有可核实的包号历史。

## 生命周期与所有权

- `io_context` 必须比其上的所有监听器、连接和流活得更久。
- `stream` 持有其连接状态的共享引用，连接持有其 UDP 引擎的共享引用。因此销毁 `connection` 对象不会使其流失效。
  传输层随最后一个句柄释放；如果需要保证送达，在释放前用 `co_await stream.drain()` 等待确认，并保持连接打开直到
  对端完成。
- `connection::close()` 使该连接的所有流失效。`listener::close()` 和监听器的析构函数使其上接受的所有连接失效，
  因此在这些连接使用期间要保持监听器存活。
- `write_all()` 和 `read_some()` 借用缓冲区，直到任务完成。

## 限制与默认值

| 设置 | 值 |
|:--|:--|
| 握手超时（`connect`、`accept`） | 10 秒；非正值只允许立即尝试一次 |
| 初始 ALPN 列表 | `{"pace-quic"}` |
| ALPN 标识符 / 编码后的列表 | 1–255 字节 / 最多 65535 字节 |
| TLS 版本 | 仅 1.3 |
| 客户端信任 | 默认使用系统信任库 |
| IPv6 监听器 | 仅 IPv6 |
| 带作用域的 IPv6 目标地址 | 保留 |

每流和每连接的流控窗口初值分别是 256 KiB 和 4 MiB，最大可增至初值的四倍。相邻的未读流分片合并到大小有限的块中，
以限制内存分配和排队开销。监听器最多可排队 256 个待接受连接。
默认空闲超时为 30 秒，可通过 `transport_options::set_idle_timeout()` 调整。

## 参见

- 运行在本模块之上的 [HTTP/3](../http3/README.zh.md)
- `udp::endpoint` 见 [UDP](../net/udp.zh.md)
- 连接前解析名称见 [DNS](../dns/README.zh.md)
- [平台支持](../platform-support.zh.md)与[构建选项](../build-options.zh.md)
- 教程：[QUIC 与 HTTP/3](../../tutorial/13-quic-and-http3.zh.md)
- [可运行示例](../../../examples/tutorial_quic.cpp)
- [RFC 9000](https://www.rfc-editor.org/rfc/rfc9000)

## 经 CONNECT-UDP 传输 QUIC

HTTP/3 URL 客户端可通过以 CONNECT-UDP 结尾的 `proxy::chain` 向源站发送 QUIC 数据包。
QUIC 通过 IPv4 或 IPv6 使用注入式数据包 I/O。外层 MASQUE 的传输选项由 `chain::quic_transport` 设置。
源站连接使用 URL 调用的 `http3::limits::quic_transport`，或统一客户端的 `http::pool_options::http3_transport`。

内层握手前，PACE 检查发送路径和两个方向通告的 DATAGRAM 帧上限，并扣除帧开销。通告的上限不足时返回
`message_size`。发送路径仍在探测时，可以使用代理请求的剩余时间。[CONNECT-UDP](../../guides/connect-udp.zh.md)
