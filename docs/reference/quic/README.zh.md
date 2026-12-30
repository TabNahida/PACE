<!-- source-hash: 7dbae9586757 -->
# QUIC

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::quic` 提供 QUIC 连接及其相互独立、可多路复用的流，由 TLS 1.3 保护，客户端默认验证对端。

| 头文件 | 包 config |
|:--|:--|
| `<pace/quic.hpp>`（内容在 `<pace/quic/connection.hpp>`：连接、监听器、流及其选项；`<pace/quic/listener_group.hpp>`：[监听器组](#监听器组)；`<pace/quic/policies.hpp>` 和 `<pace/quic/congestion.hpp>`：[策略](#策略)；`<pace/quic/load_balancer.hpp>`；`<pace/quic/qlog.hpp>`：[qlog](#qlog)） | `quic = true`（`http3 = true` 也会启用） |
| `<pace/quic/custom_policies.hpp>` | `quic = true`；仅在使用 `default_policies` 以外的策略集时需要 |

PACE 在 UDP 套接字上实现 QUIC v1 和 v2，接受数字 IPv4 和 IPv6 端点。启用 QUIC 会自动构建 PACE TLS 1.3，
并使用选定的密码学提供方。构建定义 `PACE_HAS_QUIC`，C++ 命名模块是 `pace.quic`。[DNS 解析](../dns/README.zh.md)

## 传输

监听器或客户端连接运行在一个引擎上：引擎持有 UDP socket 和定时器，并驱动自身不做 I/O 的协议核心
（见[架构](../../explanation/architecture.zh.md#tcp-与-http)）。

接收端直接扩展连续的 ACK 区间。乱序包仍可合并相邻区间，重复包号在 ECN 反馈中只计一次。
每条流直接持有首个可读片段的缓冲区，第二个片段需要等待时才分配接收队列。

用 [`tls::config`](../tls/README.zh.md) 配置证书、信任根、ALPN、ECH、票据和早期数据。
QUIC 服务端会忽略仅适用于 TCP 的 `tls::config::on_client_hello` 回调，也不会报错。

两端须启用早期数据。客户端可用 `connection::connect_early(peer, name, request)`（请求为 `std::span<const std::byte>`，
在调用返回前复制）发送可安全重放的首个请求，服务端可用 `stream::received_early_data()` 判断是否收到了早期数据。
早期数据不可用或被拒绝时，`connect_early` 用 1-RTT 密钥发送一次请求。`connect_early_batch(peer, name, requests, end)`
接受 `std::vector<std::vector<std::byte>>`，每个双向流承载一个请求，并按顺序返回被接受的前缀流；其余请求在调用返回后
通过普通流发送。`end = early_fin::finish` 时每个请求以 FIN 结尾；默认的 `early_fin::keep_open` 让流保持可写。
`resumed()`、`ech_accepted()` 和 `early_data_accepted()` 报告握手结果。

多个客户端连接共用同一个 `transport_options::tokens` 缓存即可复用地址验证令牌，选项的副本共享该缓存。
`{.versions = {quic::version::v2, quic::version::v1}}` 优先选择 v2，也允许 v1。再加上
`.initial_version = quic::version::v1`，可用 v1 发送首个 Initial，同时向服务端声明优先升级到 v2。
`.require_retry = true` 使服务端仅在验证地址后分配连接状态。
服务端在每个客户端握手完成时向它发送一个 NEW_TOKEN 令牌。令牌绑定客户端的 IP 地址和 QUIC 版本，有效期 2 小时，
只能验证一次握手，由第一个携带它并通过认证的 Initial 消耗。重放的令牌，或在服务端已记住 65,536 个尚未过期的已用令牌之后出示的令牌，不会使客户端通过验证，
服务端仍把发送量限制在已接收量的三倍以内，并可能回复 Retry。Retry 令牌有效期为 30 秒。两种令牌都用保存在内存中
的密钥封装，因此不会比监听器存活得更久。
握手后可用 `negotiated_version()` 读取使用中的版本，
握手前为空。`update_keys()` 要求握手已确认，且对端已确认当前发送密钥保护的包。可等待传输事件，直到
`can_update_keys()` 返回 true 后更新密钥。`rotate_connection_id()` 使用对端提供的备用连接 ID。
上述两个操作在前提不满足时抛出 `std::logic_error`。

`basic_listener<Policies>` 拥有监听套接字，`basic_connection<Policies>` 的每条路径拥有独立的拥塞控制器。
别名 `listener` 和 `connection` 使用 `default_policies`，其实例位于 `pace_quic` 库中。
自定义策略集需要包含 `<pace/quic/custom_policies.hpp>`。与策略无关的代码可以接受 `connection_base&` 或 `listener_base&`。

```cpp
#include <pace/quic/custom_policies.hpp>

struct policies : pace::quic::default_policies
{
    using congestion_control = pace::quic::cc::select<pace::quic::cc::cubic, pace::quic::cc::bbr_v1>;
};

void authenticated(pace::quic::basic_connection<policies>& connection)
{
    connection.congestion().use<pace::quic::cc::bbr_v1>(); // Path 0 only.
}
```

`congestion(path_id)` 返回某条已验证路径的控制器，默认为路径 0。之后新增的路径从默认构造的控制器开始，
因此要让所有路径使用同一算法，应在策略中指定（`using congestion_control = cc::bbr_v1;`）。不要跨路径变化保留该引用，
见[生命周期与所有权](#生命周期与所有权)。

默认策略为 CUBIC、恒等包变换、PACE UDP 套接字、随机 12 字节 CID、地址验证与最小 RTT 多路径调度，不使用包跟踪器。
自定义拥塞控制器满足 `cc::controller`。回调的 [`cc::sample`](#拥塞控制) 包含字节数、发送与反馈时间、RTT、以字节每秒计的交付速率、ECN 计数和应用受限标志。
`congestion_window()` 返回字节数，`pacing_rate()` 返回字节每秒。初始突发上限为 12,000 字节。
使用 PACE 原生 UDP 套接字且主路径有多个 1-RTT 帧排队时，上限可提高到当前发送速率下一毫秒的数据量，
并受该路径已确认交付的字节数和 64 个路径 MTU 的限制。对满尺寸包，积累空闲额度和逐包扣费都按最小一纳秒的间隔计算。
这个上限与系统能否在一次调用中提交多个数据报无关。
等待 UDP 发送的已保护数据（包括正在写入的数据）计入突发上限。普通数据包连同搭载的 ACK 必须满足当前拥塞窗口。使用 PACE UDP 套接字或
`io::injected::share` 时，PACE 在提交写入前复查窗口，等待套接字可写后也会复查。如果拥塞窗口或 MTU 在排队期间缩小，传输层释放该包占用的在途额度，并将可靠帧重新
排队。仅含 ACK 的包和 PTO 恢复选中的探测包可以超出窗口。探测包暂时无法入队时，恢复逻辑保留已选中的探测内容，
并在探测包入队后才增加 PTO 退避次数。可选用 `cc::new_reno`。

CUBIC 和 NewReno 按实测的平滑 RTT 计算发送速率，计算时 RTT 的下限为 1 微秒。
使用原生套接字、恒等包变换且关闭跟踪时，排队的 1-RTT 包可直接加密到工作线程的有界缓冲池中。每个工作线程最多使用四块 64 KiB 缓冲区，每个套接字最多占用其中两块。
每个包使用各自的 nonce 和认证标签。工作线程也会复用发送队列的存储空间，并在回收已确认的 STREAM 缓冲区时清零其内容。
发送方可以批量计算 AES 包头保护掩码，并通过 Linux UDP GSO 一起提交相邻的分段。
到期的 ACK 可以与允许发送的可靠帧共用一个包。如果数据因发送节奏或拥塞窗口受限，仍可单独发送 ACK。
在 Linux 上，端点仅有一条连接且原生套接字写入器空闲时，可以在本轮事件循环中提交已经组好的包。多条连接共享端点时，
各自的包先入队，写入器可以用一次系统调用发送多条连接的包。若内核只接受批次的前一部分，
其余包会留在套接字的发送队列中。流的接收缓冲区为空时，接收端可以直接接管紧凑、有序的 STREAM 载荷。
流偏移和流量控制额度只按应用数据的字节数计算。
如果反馈使恢复期限推迟，连接可以保留原定时器，在其触发时检查新期限。期限提前时会立即重新设定定时器。

如果 ACK 确认的包仍在等待提交给 UDP，或已明确被本地拒绝，连接将以协议错误关闭。
已经提交的包即使尚未收到本地写入完成通知，也可以被对端确认。

客户端可在 TLS 配置后传入包变换对象，服务端可在 TLS 配置和 CID 生成器后传入。使用应用持有的 UDP
套接字时，在端口适配器后传入。每个新绑定的套接字复制这份配置。多个端口需要共用可变状态时，
由策略保存共享状态。`encode` 和 `decode` 均可改变 UDP 载荷长度，返回 false 会丢弃该包。

连接分别协商两个方向的 RFC 9221 DATAGRAM。在连接或监听前，用
`transport_options::max_datagram_frame_size` 设置可接收的帧大小（含帧头，默认 65,527 字节，0 表示关闭接收）。
连接建立后，`max_datagram_size()` 返回可发送的最大载荷，默认情况下，对端未声明 DATAGRAM 时为 0。`send_datagram(bytes)` 将一条消息入队，
`co_await receive_datagram()` 返回一条拥有独立缓冲区的消息。发送遵循拥塞控制和速率限制，丢失后不重传。
每个方向默认最多排队 128 条，接收队列满时默认丢弃新消息。`send_datagram` 抛出 `std::system_error`：超过 `max_datagram_size()`
时为 `message_size`，发送队列满时为 `no_buffer_space`，没有可用的对端帧上限时为 `operation_not_supported`。
本端关闭接收时，`receive_datagram()` 抛出 `operation_not_supported`。

从 1.5.0 起，可用 `co_await connection.receive_datagram(buffer)` 复用自有缓冲区。
`datagram_receipt::size` 是实际写入的字节数，`truncated` 表示缓冲区不足，剩余部分随该条消息丢弃。
空消息返回 `{0, false}`。接收完成前请保持缓冲区有效，两种重载共用一个接收位置，不支持同时等待。
需要持有整条消息时，无参数版本直接移交队列中的缓冲区。

每个方向分别限制消息数与载荷字节数。超过任一限制时，默认丢弃新到的消息。
使用 `datagram_overflow::drop_oldest` 时，接收队列从头部移除足够多的旧消息以容纳新消息。
若新消息本身超过字节上限，只丢弃该消息。发送队列始终拒绝超限的入队请求。

在连接所属的 `io_context` 上调用 `connection.datagrams()` 可取得 `datagram_statistics`。
`sent` 与 `received` 按 DATAGRAM 帧统计，接收数包括因队列容量不足被丢弃的帧。
`dropped_incoming` 只统计本地接收队列丢弃，`rejected_outgoing` 统计本地发送队列拒绝和入队后因路径
MTU 等原因未能发出的消息。超过协商长度的调用不会进入队列。`lost` 按传输层判丢的数据报帧统计，
迟到的 ACK 不会回减此值，它只能用于估算网络丢包。

如果应用已通过其他方式确认对端能接收 QUIC DATAGRAM，但对端省略了 `max_datagram_frame_size`，
可在创建监听器或连接之前设置 `options.assume_peer_max_datagram_frame_size = 1200;`（1.1.1 起可用）。
该兼容选项默认关闭。收到对端传输参数后，仅在缺少该字段时才使用假定值。对端显式声明的值始终优先，包括 0。
1200 字节包含帧头，应用载荷最多 1199 字节，当前路径 MTU 可能进一步降低此值。发送前请查询 `max_datagram_size()`。
此选项不改变本端的接收上限，也不会开启 HTTP Datagrams。仅对已知兼容的对端使用，否则对端可能关闭连接。

`connection::statistics()` 返回 RTT、拥塞窗口、在途字节数、发送速率（字节/秒）、已发送和已验证接收的受保护包数与字节数，以及判定丢失的包数。

### 与应用共用 UDP 套接字

将端点的 `packet_io` 策略设为 `pace::quic::io::injected`，并传入
`pace::quic::io::injected::share(socket)` 作为端口适配器。应用持有已绑定的套接字，并在所属上下文上执行接收循环。
应用对完整的数据报分类，通过 `inject()` 将 QUIC 数据报交给端点。在该套接字上调用 `send_to()`、`send()` 或
`send_batch()` 时，应用与 QUIC 共用同一个发送许可。写入正在进行时，双方都会等待，包括等待套接字可写的情况。

端点和未完成操作结束前，保持套接字存活且地址不变。自行提供 `injected::send` 回调时，应用应协调回调与同一底层
传输上的其他发送方。注入端口只有一个套接字：换用其他本地地址的 `add_path`、`rebind` 或 `migrate` 报告
`operation_not_supported`，`switch_route` 和 `switch_ports` 即使只换远端端口也同样报告；
`set_preferred_address` 和 `add_port` 抛出 `std::logic_error`。
[`io::injected`](#包变换包-io-与连接-id) ·
[QUIC 教程中的端口共享示例](../../tutorial/13-quic-and-http3.zh.md#共用-udp-端口)

### 连接迁移与 NAT rebinding

客户端可以在流保持打开时更换本地 UDP 端点。传入本地 IP 地址，端口填零可让系统分配可用端口。

```cpp
co_await connection.rebind({"127.0.0.1", 0});
auto bound = connection.local_endpoint();
```

如果另一个 IP 地址或端口也能到达同一台 QUIC 服务端，可用
`co_await connection.migrate(bound, alternate_peer)` 探测该端点。两个接口都会等待握手确认。
如果对端使用连接 ID，还会等待可用的新 CID。验证期间，客户端继续通过旧路径通信。
连续三次探测超时后验证放弃（RFC 9000 第 8.2.4 节），报告 `std::errc::timed_out`，旧路径仍可使用。
探测前的等待没有单独的时限，可用 [`with_deadline`](#超时) 限制。
切换成功后，可通过 `local_endpoint()` 和 `remote_endpoint()` 查询当前端点。

`hop_ports(ports, interval)` 在当前服务端地址上依次访问每个远端端口，每次完成验证的迁移前等待 `interval`。
端口列表须非空、不含 0，间隔须为正（否则抛出 `std::invalid_argument`）。某次探测失败时报告其错误，之前的路由仍可使用。

服务端可调用 `listener.set_preferred_address(local)` 绑定第二个指定地址的 UDP 端口，并在之后的握手中将其通告为
首选地址（RFC 9000 第 9.6 节）。该函数返回实际绑定的地址；通配地址或带作用域的地址抛出 `std::invalid_argument`，
第二次调用或在使用注入端口的监听器上调用时抛出 `std::logic_error`。客户端用 `preferred_addresses()` 读取经认证的地址（按本地地址族偏好排序），
再调用 `migrate(connection.local_endpoint(), address)` 迁移。其他连接仍使用原端口。首选端口只接收服务端已签发的
连接 ID 的数据包：新客户端发到该端口的首个 Initial 会被丢弃。

要在多个端口上监听（例如客户端在其中跳转的端口范围），对每个端口调用一次 `listener.add_port(local)`。每次调用绑定
另一个 UDP 套接字，为同一个监听器供数：新客户端可在任一端口上开始握手，并像其他连接一样被接受；Retry、版本协商和
无状态重置从数据报到达的端口回复；连接从其客户端数据包到达的端口回复。客户端用 `hop_ports()` 或 `migrate()`
移到另一个端口时，按普通迁移验证，之后服务端从新端口回复。`add_port` 返回绑定的地址（端口为 0 时为系统选定的端口），
可以绑定通配地址，可调用任意次；这些套接字随监听器一起关闭。在使用注入端口的监听器或监听器组中的监听器上调用时
抛出 `std::logic_error`（组的端口属于每个工作线程，可改为每个端口使用一个组），绑定失败时抛出 `std::system_error`。
每个端口占用一个套接字描述符和一个带 64 KiB 缓冲区的接收循环，在 Linux 上使用批量接收时约 576 KiB：端口范围达到数百
或数千个时，应改用防火墙把整个范围转发到一个端口（DNAT）。

当服务端观察到客户端 UDP 地址变化时，会自动验证新路径，包括 NAT 更换外部端口的情况。
服务端可在监听前在传输选项中设置 `active_migration = false`。此时客户端调用 `rebind`、`hop_ports`、
`switch_route`、`switch_ports`，或用 `migrate` 迁移到非首选地址时，会得到 `operation_not_supported`；
使用原 CID 的 NAT 端口变化仍可完成验证。
路径策略的 `accept` 返回 false 时，`migrate` 和 `add_path` 报告 `permission_denied`。IP 地址改变时会重置 RTT 和
拥塞控制估计值，仅端口改变时保留这些估计值。

服务端在构建并保护好数据包之后，才扣减候选路径的防放大额度。如果数据包准备失败，剩余额度仍可用于发送连接关闭帧。

启用 qlog 后，`quic:tuple_assigned` 记录本地和远端地址，
`quic:migration_state_updated` 通过对应的元组 ID 记录探测、验证、完成或放弃。
可以用 PATH_CHALLENGE 和 PATH_RESPONSE 帧中相同的八字节 `data` 值匹配一次探测及其响应。

#### 不经验证切换路由

`switch_route(local, remote, linger)`（1.1 新增）立即把客户端移到另一条路由，不做路径验证。此后的每个数据包都从
`local`（端口 0 时在临时端口上打开新套接字）发往 `remote`，并立即跟上一个 PING。`local` 可以任意改变，地址也可以换，
但 `remote` 必须是当前服务端地址，端口可同可异：地址族、地址以及带作用域的 IPv6 地址的作用域都必须与
`remote_endpoint()` 一致。服务端签发了备用连接 ID 时使用新的连接 ID（RFC 9000 第 9.5 节），否则沿用当前的。离开的路由
（其套接字与服务端端口）保留 `linger` 时长：其套接字不再发送应用数据，但仍接收该服务端地址发来的数据包（对切换前所发
数据包的应答），并在原处用该路由所用的连接 ID 应答来自该地址的 PATH_CHALLENGE，使同一个连接 ID 不会出现在两条路由上。
来自其他地址的数据包在那里被拒绝。保留期结束时路由关闭：其连接 ID 被退役，套接字若不再使用则关闭。`linger` 为零时立即关闭；连接关闭时，其保留中的路由也随之结束。`local` 就是当前
套接字时只换服务端端口，保留期内该套接字仍接收原地址的数据包，就像 DNAT 之后在途应答仍来自原端口那样。与 `migrate`
一样，调用会等待握手确认（只受外层边界限制）；只要本地 IP 地址不变就保留 RTT 和拥塞控制状态（本地 IP 地址改变时
重置，RFC 9000 第 9.4 节）。流、DATAGRAM、keep-alive 和空闲计时器照常运行。

`switch_ports(ports, interval, linger)`（1.1 新增）是不经验证的端口跳跃：每隔 `interval`，从当前本地地址上的新套接字以
`switch_route` 切到当前服务端地址的下一个端口。其计划的检查与 `hop_ports` 相同，`linger` 为负时同样抛出
`std::invalid_argument`。

每条保留中的路由在关闭前一直占用它所用的服务端连接 ID，而 PACE 客户端只允许服务端签发四个（active_connection_id_limit）：
一个正在使用，一个留作下次切换的备用，两个供保留中的路由使用。某次切换后已无备用 ID 时，持有最旧保留 ID 的路由会提前
关闭，使该 ID 退役，服务端便能在下次切换前签发新的；若切换时仍没有备用 ID，则沿用当前连接 ID，两条路由因此可被关联。
要让每条路由保留满 `linger`，应使 `linger` 不超过跳跃间隔 `interval` 的约两倍。

只换本地套接字（同一或另一个本地地址上）是普通的 RFC 9000 迁移：事先探测是可选的（第 9.1 节），服务端自行验证客户端的新
地址，PACE 服务端就是如此。RFC 9000 没有服务端迁移，因此换服务端地址会被拒绝，IPv4 服务端地址的 IPv4 映射 IPv6 形式也属于
另一个地址族，同样被拒绝；换服务端地址（例如首选地址，第 9.6 节）时用 `migrate`，它会先验证。与当前服务端地址相同的首选
地址在这里只是另一个端口，PACE 服务端先在其上验证客户端，再从该端口应答。换服务端端口同样超出了 RFC 9000，所以需要显式选
择：只有在该端口接收客户端数据包、并跟随客户端地址变化的服务端上才可行，例如防火墙把端口范围转发（DNAT）到同一个套接字的
服务端，或用 `add_port` 监听多个端口的 PACE 监听器。Hysteria 2 的端口跳跃正是这样连上以 `DisablePathManager` 运行的
quic-go 服务端的；这类服务端从不应答 PATH_CHALLENGE，因此 `migrate` 和 `hop_ports` 在那里会在三次探测超时后放弃。服务端不
跟随的路由会在原路由关闭后让连接只能等到空闲超时；不了解服务端时应优先使用 `migrate`。

```cpp
using namespace std::chrono_literals;

// A Hysteria 2 style hop: a new socket and the next port of the server's range every 30 seconds.
co_await connection.switch_ports({20000, 20001, 20002}, 30s, 2s);
```

`switch_route` 在端口为 0、地址族不一致、服务端地址不是当前地址或 `linger` 为负时抛出 `std::invalid_argument`；在
服务端、`connect()` 之前，以及另一个 `migrate` 或 `switch_route` 正在进行时抛出 `std::logic_error`；在注入端口上、路径 0 已被放弃后，或服务端
禁止主动迁移时（即使目标是首选地址，`migrate` 会先验证它），抛出 `std::system_error`（`operation_not_supported`）；
路径策略拒绝 `remote` 时抛出 `std::system_error`（`permission_denied`）。以当前路由调用时什么也不做。`switch_ports`
在 `hop_ports` 或另一个 `switch_ports` 运行时抛出 `std::logic_error`，在服务端也报告 `operation_not_supported`。若把
`local` 绑定到验证迁移刚刚离开的套接字的端口，在该套接字发完最后一个应答之前，可能因地址已被占用而失败。

### 多路径协商与验证

在客户端和服务端的传输选项中分别设置 `initial_max_path_id = 2`，即可在握手中允许路径 0、1、2。
默认值是 `std::nullopt`。只有一端启用时，连接使用普通单路径 QUIC。设为 0 可以协商扩展并只启用路径 0；
握手后任一端都可以调用 `connection.increase_max_path_id(n)` 提高本端公布的上限。PACE 的本地上限可设为 0 至 8，
恢复会话时也会重新协商。

```cpp
if (connection.multipath_negotiated())
{
    auto id = co_await connection.add_path({"127.0.0.1", 0}, connection.remote_endpoint());
    auto paths = connection.validated_paths(); // Includes path 0 and the new ID.
}
```

额外路径由客户端发起；未协商多路径时，`add_path` 报告 `operation_not_supported`。`add_path` 等待握手确认、可用的路径 ID、
双方为同一路径 ID 发放 CID、对端确认收到客户端 CID，以及对端对填充探测包的匹配响应。连续三次探测超时后验证放弃，
报告 `std::errc::timed_out`；验证前的等待只受外层边界限制（见[超时](#超时)）。
服务端独立验证返回路径，并按新路径的收包字节数限制验证前的发送量。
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
using listener_type = pace::quic::basic_listener<standby>;
```

`primary_backup` 使用可用路径中最小的 ID，初始为路径 0。当该路径受发送节奏或拥塞窗口限制时会等待。
两种策略都优先使用对端标记为可用的路径。`connection.set_path_backup(id, true)` 请求**对端**将路径作为备用，
传入 `false` 可重新通告为可用。自定义调度器接收非空的 `std::span<const sched::path_candidate>`，返回候选路径 ID。

已有其他已验证路径时，连续三次探测超时且未收到确认、本地套接字故障、套接字连续三个探测超时周期都不可写，
或对端发来 PATH_ABANDON，都可触发切换。路径的套接字不可写期间，由于它排队的包都还没发出，其探测计时器暂停；在连接
唯一的路径上，它会一直等到套接字可写，或由空闲超时关闭连接。
尚未确认的可靠帧会在存活路径上重传。如果最后一条已验证路径失效时备用路径仍在验证，排队的流数据会等到收到匹配的挑战响应后再发送。
等待期间，`validated_paths()` 返回空列表，原有验证期限仍然有效。
已发出的 DATAGRAM 不重传。可用 `validated_paths()` 查询存活路径。
统计中的包数和字节数覆盖整条连接，RTT、拥塞指标和 `path_mtu` 对应当前选择的发送路径。
每条已验证路径独立探测 MTU 和验证 ECN。发送或故障切换后重传 STREAM 时，按所选路径的 MTU 分段。
调度 DATAGRAM 时只考虑能容纳完整帧的路径。如果排队期间所有可用路径的 MTU 都降到帧大小以下，发送端会丢弃该数据报。

连接建立后，在所属 IO 上下文调用 `connection.statistics(path_id)`，可取得
`std::optional<pace::quic::path_statistics>` 快照。遍历 `validated_paths()` 可查询每条路径，单路径连接使用 ID 0。
未知、验证中或已退役的 ID 返回 `std::nullopt`。快照包含平滑、最小和最近 RTT（微秒）、拥塞窗口和在途字节数、
发送速率（字节/秒）、路径 MTU（UDP 载荷字节数）、ECN 状态，以及本端（`local_backup`）和对端（`peer_backup`）
通告的备用状态。尚无 RTT 样本时，`min_rtt` 为零。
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

握手确认后，传输层在每条已验证路径上发送加密的 PING，用 PADDING 填充到指定的 UDP 载荷大小。
只有在该路径的包号空间内覆盖探测包号的 ACK 才能确认这个大小。`connection.statistics().path_mtu` 返回当前路径的
UDP 载荷上限，单位为字节，不含 IP 和 UDP 头。`connection.max_datagram_size()` 以可用路径中最大的 MTU 为基础，扣除 QUIC
封装开销，并受对端 DATAGRAM 帧上限约束。在连接或监听前设置接收端的
`transport_options::max_datagram_frame_size` 可调整接收帧上限。

每条新路径从 1200 字节开始探测。首次增大探测报文时，UDP 载荷目标为 1252 字节，以预留 CONNECT-UDP 的开销。
握手确认后，如果待发数据充足，连接交付首个窗口的数据后即可开始探测。恢复连接若发过早期数据，仍会等待原定的启动时间。
发送探测包须有足够的发送节奏和拥塞窗口额度，只有确认探测包的 ACK 才能提高载荷上限。
Linux 原生 UDP 套接字以出口网卡的 MTU 和对端声明的 UDP 载荷上限为界。确认以太网标准大小的报文后，
每次增大探测载荷至多翻倍。若无法获知网卡 MTU，则按 1500 字节链路探测，IPv4 和 IPv6 的 UDP
载荷上限分别为 1472 和 1452 字节。对于大于 1200 字节的探测包，同一尺寸连续三次探测失败后会缩小搜索范围。
在 1200 字节时，收不到 ACK 会推迟下次探测，路径是否可达由恢复机制判断。若本地明确报告 1200 字节的报文过大，则该路径不可用。结果低于上限时，
十分钟后重新尝试增大。大数据包连续丢失时回退到 1200 字节并重新探测，可靠流数据按新上限重新分段，
排队中的超长 DATAGRAM 会被丢弃。单独丢失探测包不会缩小拥塞窗口。使用自定义包变换或套接字无法禁止
IP 分片时，保持 1200 字节上限。

qlog 的 `quic:mtu_updated` 通过元组标识路径，并记录新估计值、已有的旧估计值和搜索完成标记
`done`。多路径连接还记录 `data.path_id`，可区分共享地址元组的路径。探测包的发送和丢失事件带有 `is_mtu_probe_packet` 标记。
参见 [RFC 8899](https://www.rfc-editor.org/rfc/rfc8899.html) 和
[QUIC 路径 MTU 探测](https://www.rfc-editor.org/rfc/rfc9000.html#section-14.3)。

### 显式拥塞通知（ECN）

PACE 会在每条活动的 IPv4 或 IPv6 路径上，用 ECT(0) 标记需要对端确认的普通 1-RTT 包。
试探最多标记十个包，最长持续三个探测超时周期（PTO）。握手确认前的试探时限也计入对端的最大 ACK 延迟。
纯 ACK、路径验证包、MTU 探测包和 PTO 探测包保持未标记。接收端按包号空间分别累计 ECT(0)、ECT(1) 和 CE，并通过 ACK_ECN 回报。
同一 UDP 数据报中合并的多个 QUIC 包分别计数，重复包只计一次。

当 ACK 推进最大确认包号且计数通过校验时，路径进入可用状态。经过验证的 CE 计数增加时会通知被确认路径的拥塞控制器。PATH_ACK 可以从另一条路径返回。
自定义控制器可实现 `on_ecn_ce(const cc::sample&)` 单独处理 CE。未实现该成员的控制器通过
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
#include <pace/quic/custom_policies.hpp>
#include <pace/quic/load_balancer.hpp>

struct routed : pace::quic::default_policies
{
    using connection_id = pace::quic::cid::quic_lb;
};

pace::quic::basic_listener<routed> listen_routed(
    pace::io_context& io, const pace::tls::config& tls, pace::udp::endpoint local,
    pace::quic::cid::quic_lb issuer)
{
    return {io, local, tls, issuer};
}
```

可用 `pace::quic::cid::quic_lb issuer(pace::quic::cid::lb_config({.server_id_size = 3, .nonce_size = 8, .key = key}),
{std::byte{0}, std::byte{0}, std::byte{7}});` 指定路由配置和服务器 ID。
轮换时先在负载均衡器安装新配置，再调用 `issuer.rotate(next, server_id)`。共享该签发器的监听器随后用新编号签发 CID。
仍有连接使用旧 CID 时，负载均衡器要保留旧配置。在线轮换保持 CID 总长度，加密模式使用新密钥。nonce 空间耗尽后，签发器使用保留编号 7 生成随机 CID，由负载均衡器执行回退路由。进程重启后创建新的签发器时，应使用新的密钥和编号。
需要跨重启沿用同一配置时，可从持久化存储分配唯一 nonce，交给 `lb_config::encode(server_id, nonce)`。明文模式要求 nonce 之间无法关联。

```cpp
namespace pace::quic::cid
{
struct lb_options
{
    unsigned rotation = 0;           // Config rotation codepoint, 0 to 6.
    std::size_t server_id_size = 0;  // Bytes of server ID in each CID.
    std::size_t nonce_size = 0;      // Bytes of nonce in each CID.
    std::vector<std::byte> key;      // Empty for plaintext CIDs, or a 16-byte AES key.
    bool encode_length = true;       // Whether the first octet encodes the CID length.
};

class lb_config
{
public:
    explicit lb_config(const lb_options& options);
    unsigned rotation() const noexcept;
    std::size_t cid_size() const noexcept;
    std::vector<std::byte> encode(std::span<const std::byte> server_id, std::span<const std::byte> nonce) const;
    std::optional<std::vector<std::byte>> decode(std::span<const std::byte> cid) const;
};

class quic_lb
{
public:
    quic_lb(lb_config config, std::vector<std::byte> server_id);
    std::vector<std::byte> operator()() const;
    void rotate(lb_config next, std::vector<std::byte> server_id);
};
}
```

`lb_config` 是一份不可变的路由配置。草案不允许的长度或密钥会使构造函数抛出 `std::invalid_argument`，例如轮换编号
大于 6、服务器 ID 为空、nonce 短于 4 字节或密钥不是 16 字节。`cid_size()` 是每个线上 CID 的长度。`decode(cid)`
接受完整的线上 CID，包括服务端自用的后缀。`quic_lb` 是一种 `connection_id` 策略：各副本在监听器和工作线程之间共享
同一个 nonce 序列和轮换状态。`rotate` 保持运行中监听器的线上 CID 长度，新配置会改变长度时抛出 `std::invalid_argument`。

### 确认频率

PACE 按 [draft-ietf-quic-ack-frequency-14](https://www.ietf.org/archive/id/draft-ietf-quic-ack-frequency-14.html)
实现确认频率扩展，使用草案的临时码点。每个端点都通告 `min_ack_delay`（`transport_options::min_ack_delay`，默认
1 ms），并遵循对端发来的 ACK_FREQUENCY 和 IMMEDIATE_ACK 帧：未确认的触发确认的包多于所请求的阈值时，或经过所请求
的延迟后发送确认；收到 IMMEDIATE_ACK、乱序超过所请求的重排阈值，以及阈值大于 1 时一串 CE 标记中的第一个包，都会
立即确认。收到请求之前沿用 RFC 9000 的规则：每两个触发确认的包确认一次，乱序包立即确认。

1-RTT 发送端按路径记录最近 256 个判丢包的包号和时间。只有当前路径上迟到的 ACK 证实误判后，
才会暂时提高该路径的判丢阈值。包数阈值最多 256，时间阈值结合 RTT 波动和对端确认延迟，
自适应部分最多 250 ms，不缩短原有等待。两秒内没有再观察到明显乱序就恢复默认阈值。
路径迁移会清空学习结果。握手包和 0-RTT 不参与学习。

设置 `request_ack_frequency` 后，单路径连接上的发送端会请求对端减少确认：至多每十个触发确认的包、每个拥塞窗口四次
确认一次，每个往返至少四次，但不晚于对端自己的 `max_ack_delay`；乱序达到三个包（判丢的初始包数阈值）时立即确认。
它每个往返至多更新一次请求，探测超时包携带 IMMEDIATE_ACK。该选项默认关闭：减少 ACK 能降低接收端和反向路径的开销，
但发送端的拥塞控制和丢包检测得到的反馈更粗。

当窗口最多容纳 32 个完整包，且最近两秒内判丢的 1-RTT 包仍未收到确认时，发送端将请求的
确认延迟从平滑 RTT 的四分之一缩短到八分之一，仍遵守对端的延迟上下限。合并确认的包数阈值
保持不变，反向路径上的 ACK 数量可能增加。窗口增大、判丢记录过期或迟到的 ACK 证实乱序后，
恢复常规延迟策略。

### 监听器组

`basic_listener` 在一个 `io_context` 上服务它的端口。`basic_listener_group` 则由 [`runtime`](../runtime/README.zh.md)
的每个工作线程共同服务一个 UDP 端口：`group[i]` 是工作线程 i 的监听器，只在 `workers.context(i)` 上使用，在那里
接受该工作线程拥有的连接。

```cpp
#include <pace/quic.hpp>
#include <pace/runtime.hpp>

pace::task<void> serve(pace::quic::listener& listener)
{
    for (;;)
    {
        auto connection = co_await listener.accept();
        // ……在本工作线程上服务这个连接……
    }
}

void run(const pace::tls::config& tls)
{
    pace::runtime workers(4);
    pace::quic::listener_group group(workers, {"0.0.0.0", 4433}, tls);
    for (std::size_t i = 0; i < group.size(); ++i)
    {
        workers.context(i).spawn(serve(group[i]));
    }
    workers.run();
}
```

内核按地址对 UDP 数据报做哈希，而客户端的 NAT 重新绑定、客户端迁移以及多路径的每条路径都会改变地址，所以监听器组
改为按连接 ID 路由。每个工作线程签发的连接 ID 以它的序号结尾：即连接 ID 策略给出的 ID 再追加一个八位组，因此策略的
ID 最多 19 个八位组。目标连接 ID 以某个工作线程序号结尾的数据报都会到达该工作线程。客户端的第一个 Initial 包和 0-RTT
包带的是客户端自选的连接 ID。在内核按地址把一个端口的数据报分散到其各套接字上的系统（Linux、FreeBSD）上，它们留在
收到它们的套接字所属的工作线程，该地址之后的每个包也都到达这里，即使客户端选的 ID 恰好以另一个工作线程的序号结尾。
在由一个套接字接收所有数据报的系统上，它们交给该八位组所指的工作线程或该连接 ID 的哈希所选的工作线程，使每次重传都
到达同一个工作线程。

服务器的连接 ID 投入使用之后，数据报按下面的方式到达它的工作线程：

```mermaid
flowchart TD
    dgram["目标连接 ID 以工作线程 k<br/>的八位组结尾的数据报"] --> ebpf{"Linux 且已加载<br/>eBPF 程序？"}
    ebpf -->|是| own["内核把它交给<br/>工作线程 k 的套接字"]
    ebpf -->|否| arrive["它到达某个工作线程的套接字：<br/>按地址哈希，或唯一的那个套接字"]
    arrive --> same{"那是工作线程 k 吗？"}
    same -->|是| handle["由工作线程 k 处理"]
    same -->|否| forward["经队列交给工作线程 k，<br/>并唤醒它的上下文"]
    own --> handle
    forward --> handle
```

- **Linux。** 每个工作线程以 `SO_REUSEPORT` 把自己的套接字绑定到该端口并从它发送，所以回复保持客户端所用的地址。
  挂在这些套接字上的 eBPF 程序（`SO_ATTACH_REUSEPORT_EBPF`）从 `BPF_MAP_TYPE_REUSEPORT_SOCKARRAY` 中选出拥有者的
  套接字；其他数据报仍由内核哈希分配。PACE 自行汇编该程序，用 `bpf()` 系统调用加载，不依赖 libbpf。加载需要
  CAP_BPF（Linux 5.8 起）或 CAP_SYS_ADMIN；非特权 BPF 不包括这类程序和映射。加载失败时，`routing()` 报告
  `worker_routing::forwarding`，`routing_diagnostic()` 给出失败的调用及错误。
- **转交。** 没有 eBPF 程序时，收到其他工作线程连接的数据报的工作线程在进程内通过队列转交，并唤醒对方的 context。
  `forwarded_datagrams()` 统计这些数据报。FreeBSD 用 `SO_REUSEPORT_LB` 绑定。macOS 上端口的所有数据报都由同一个
  套接字收到，其他工作线程经由它接收。
- **单套接字。** 没有 `SO_REUSEPORT` 的系统（Windows）上，以及设置了 `listener_group_options::single_socket` 时，
  只有第一个工作线程绑定套接字。它接收所有数据报，并替所有工作线程发送数据包，对它们都应用自己的包变换。它会告诉
  各工作线程其数据包的结果，因此对路径来说过大的数据报会计入该工作线程的路径 MTU 探测；一个工作线程有 1,024 个
  尚未结算的数据包时暂停转交。若第一个工作线程的监听器先于其他工作线程关闭，它自己的连接和 `accept()` 照常结束
  （`is_open()` 变为 false），但套接字保持打开，新连接交给其他工作线程，直到最后一个工作线程关闭：各工作线程可以按
  任意顺序排空。

各工作线程共享 Retry 与 NEW_TOKEN 令牌的密钥，因此一个工作线程签发的令牌在其他工作线程也有效；它们还共享无状态
重置令牌的密钥。发往监听器已关闭的工作线程的数据报，由收到它的工作线程以客户端会接受的无状态重置作答。来自客户端的
无状态重置不带服务器的连接 ID，由每个工作线程核对，整个组每秒最多 1,024 次。路径外的同形垃圾包也会消耗这一额度，
因此在这类流量下，客户端的重置可能得不到核对，其连接改由空闲超时结束。`dropped_datagrams()` 统计在工作线程之间
丢失的数据报。

工作线程序号所在的最后一个八位组在线上可见：观察者能看出连接由哪个工作线程服务，并能凭这几个比特关联迁移前后的
连接 ID。使用 `cid::quic_lb` 签发器时，这个八位组作为服务端自用八位组跟在 QUIC-LB 连接 ID 之后，并计入编码的长度，
所以外部负载均衡器仍能解出服务器 ID；照常调用 `rotate` 即可。签发器的各副本在工作线程之间共享状态。

监听器组中的监听器不能 `set_preferred_address` 或 `add_port`（`std::logic_error`）：端口属于每个工作线程。

在各工作线程共用端口之前，监听器组先不带 `SO_REUSEPORT` 绑定一次该端口，因此已被其他套接字占用的端口会以
`address_in_use` 失败，而不会被共用。之后同一用户的进程仍可带 `SO_REUSEPORT` 绑定该端口：它会收到部分数据报，
并可能替换 eBPF 程序。端口不能与他人共用的服务器应使用自己专属的用户运行，与使用 `reuse_port` 的 TCP 监听器相同。

### qlog

在客户端或监听器的传输选项中设置 `transport_options::qlog` 即可跟踪其连接，与策略集无关。每条连接会生成一份
RFC 7464 JSON 文本序列。两端日志的 `group_id` 都是原始目的 CID，可用于关联同一条连接。使用文件输出时，先创建目标目录。

```cpp
pace::quic::listener listen_traced(
    pace::io_context& io, pace::udp::endpoint bind, const pace::tls::config& server)
{
    return pace::quic::listen(io, bind, server, {.qlog = pace::quic::trace::qlog::directory("traces")});
}
```

客户端向 `connection` 或 `quic::connect` 传入相同的传输选项。默认构造的 `trace::qlog` 写入 `QLOGDIR`
指定的目录；该变量未设置或为空时不输出。`transport_options::qlog` 默认为空，即不启用 qlog。请在构造端点时传入传输选项。

使用回调时，向 `trace::qlog(factory)` 传入工厂函数。每条连接调用一次工厂函数，参数是建议文件名。
工厂返回的写入函数每次收到一条完整记录，类型为 `std::string_view`，仅在调用期间有效。
使用内存时，向 `trace::qlog::streams(factory)` 传入工厂，按文件名创建并保存各自的
`std::shared_ptr<std::ostringstream>`。回调在连接的 IO 上下文中同步执行。
工厂返回空写入函数可以跳过这条连接。写入函数抛出异常后，该连接停止输出日志。[`trace::qlog`](#包跟踪)

日志记录连接建立与关闭、地址元组、发包、收包、丢弃和丢失，还包含帧头、传输参数、RTT、拥塞指标、
拥塞控制器的状态变化和 TLS 密钥代际。包记录保留长度和帧元数据，省略载荷字节、流量密钥和令牌内容。
多路径连接中，路径相关事件按[上文](#数据调度与故障切换)所述携带路径 ID。

qlog 输出遵循 [qlog 主 schema 第 15 版](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-main-schema-15.html)
和 [QUIC 事件第 14 版](https://www.ietf.org/archive/id/draft-ietf-quic-qlog-quic-events-14.html)。
通告 `min_ack_delay` 或设置了 `request_ack_frequency` 的端点还会声明 `urn:pace:qlog:ack-frequency-1`：其中的
`ack_frequency`、`immediate_ack` 帧和 `min_ack_delay` 传输参数由 [PACE ACK Frequency CDDL](ack-frequency.cddl) 描述。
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

以下概要省略了属性：访问器、统计、`listen`、`max_datagram_size`、`validated_paths`、`congestion` 以及 `cid` 和
`trace::qlog` 的返回值都带有 `[[nodiscard]]`。

### `stream_type`

`stream_type::bidirectional` 和 `stream_type::unidirectional` 指定 `connection::open_stream()` 打开的流的方向。

### `version`

```cpp
enum class version : std::uint32_t
{
    v1 = 0x00000001, // RFC 9000
    v2 = 0x6b3343cf  // RFC 9369
};
```

PACE 实现的 QUIC 版本。其他取值只出现在版本协商中。`transport_options::versions` 和 `initial_version` 使用这些值，
`connection_base::negotiated_version()` 返回 `std::optional<version>`，握手前为空。

### `early_fin`

`early_fin::keep_open` 让 `connect_early_batch` 的每个流在请求之后保持可写；`early_fin::finish` 在每个请求的最后
字节后发送 FIN。

### 配置

`tls::config` 用于客户端和服务端。服务端可用 `crypto::credentials::from_pem_files(chain, key)` 加载 PEM 证书链
与未加密私钥；私钥必须与叶证书匹配。客户端默认使用系统信任库，可用
`crypto::trust_store::system_default()->with_roots_from_pem_file(path)` 添加信任根。

使用双向 TLS 时，在客户端设置 `identity` 或 `select_client_identity`；在服务端设置
`client_auth = pace::tls::client_authentication::require` 并配置客户端验证策略。[客户端证书](../tls/README.zh.md#客户端证书)

连接或监听器的 `tls::config::alpn` 为空时使用 `{"pace-quic"}`。SNI 虚拟主机各自提供 ALPN 列表，
请在调用 `tls::add_server_name` 前显式设置每个目标配置的 `alpn`。每个标识符占 1–255 字节，编码后的列表最多 65535 字节。
服务端按自己的顺序选择第一个客户端也提供的协议；没有交集时握手失败。`connection::selected_protocol()` 返回协商结果。

`quic::transport_options` 设置版本、握手和空闲超时、Retry、地址验证令牌、迁移和多路径、DATAGRAM 接收上限、qlog、
流控窗口与流数量上限，以及确认频率。
连接和监听器构造时复制配置，传输选项的副本共享客户端地址验证令牌缓存。

### `transport_options`

```cpp
struct transport_options
{
    std::vector<version> versions{version::v1, version::v2};
    std::optional<version> initial_version;
    std::optional<std::chrono::milliseconds> handshake_timeout = std::chrono::seconds(10);
    bool require_retry = false;
    std::shared_ptr<token_cache> tokens = std::make_shared<token_cache>();
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);
    bool active_migration = true;
    std::optional<std::uint32_t> initial_max_path_id;
    std::size_t max_datagram_frame_size = 65527;
    std::optional<trace::qlog> qlog;
    // Added in 1.1.
    std::uint64_t initial_max_data = 4 * 1024 * 1024;
    std::uint64_t initial_max_stream_data = 256 * 1024;
    std::uint64_t max_data_window = 16 * 1024 * 1024;
    std::uint64_t max_stream_data_window = 1024 * 1024;
    std::uint64_t initial_max_streams_bidi = 64;
    std::uint64_t initial_max_streams_uni = 64;
    std::optional<std::chrono::microseconds> min_ack_delay = std::chrono::milliseconds(1);
    bool request_ack_frequency = false;
    std::optional<std::chrono::milliseconds> keep_alive{};
    // Added in 1.1.1.
    std::size_t assume_peer_max_datagram_frame_size = 0;
    // Added in 1.5.0.
    std::size_t max_queued_datagrams = 128;
    datagram_overflow receive_overflow = datagram_overflow::drop_newest;
    std::size_t max_queued_datagram_bytes = std::size_t{8} * 1024 * 1024;
};
```

聚合类型：按上述顺序用指定初始化器设置字段，或直接赋值。无效值在创建连接或监听器时抛出 `std::invalid_argument`，
赋值时不检查。

| 字段 | 类型 | 默认值 | 含义 |
|:--|:--|:--|:--|
| `versions` | `std::vector<version>` | `{version::v1, version::v2}` | 客户端提供或服务端接受的版本，按偏好排序：一个，或两个不同的版本 |
| `initial_version` | `std::optional<version>` | 空：`versions.front()` | 客户端首个 Initial 包的版本，必须在 `versions` 中 |
| `handshake_timeout` | `std::optional<std::chrono::milliseconds>` | 10 秒 | 限制客户端握手，超时抛出 `timed_out`；在服务端从客户端的第一个 Initial 起限制每个传入握手，超时的连接在 `accept()` 看到之前就被放弃。为空时只有空闲超时和外层边界限制握手。必须为正 |
| `require_retry` | `bool` | `false` | 服务端：先用 Retry 验证每个新客户端的地址，代价是多一次往返 |
| `tokens` | `std::shared_ptr<token_cache>` | 新建的缓存 | 客户端：保存地址验证令牌，供之后连接同一服务端时使用。选项的副本共享该缓存。为空指针时不保存令牌 |
| `idle_timeout` | `std::optional<std::chrono::milliseconds>` | 30 秒 | 无活动达到该时长后关闭连接（`max_idle_timeout`），对端的值更短时以对端为准。为空时本端不设空闲超时。必须为正，最多一年 |
| `active_migration` | `bool` | `true` | 是否允许对端把连接迁移到新地址。`false` 时发送 `disable_active_migration` |
| `initial_max_path_id` | `std::optional<std::uint32_t>` | 空：不启用多路径 | 以该初始路径 ID 上限提供多路径 QUIC（RFC 10069）；0 只协商路径 0。最多为 8 |
| `max_datagram_frame_size` | `std::size_t` | 65527 | 可接收的最大 DATAGRAM 帧字节数，含帧头；0 表示不提供 DATAGRAM。最多 65527 |
| `qlog` | `std::optional<trace::qlog>` | 空：不启用 qlog | 通过该目标为每条连接写入 qlog，与策略无关 |
| `initial_max_data` | `std::uint64_t` | 4 MiB | 对端在本端追加额度前可在整条连接上发送的流数据字节数（`initial_max_data`）。它同时限制本端在所有流上缓冲待发送的数据量，含未确认的数据。至少 1200，至多 `max_data_window` |
| `initial_max_stream_data` | `std::uint64_t` | 256 KiB | 对端在本端追加额度前可在每个流上发送的字节数（`initial_max_stream_data_bidi_local`、`_bidi_remote` 和 `_uni`）。它同时限制单个流缓冲待发送的数据量。至少 1200，至多 `max_stream_data_window` |
| `max_data_window` | `std::uint64_t` | 16 MiB | 应用读取速度跟得上到达速度时，连接接收窗口最多可增长到的大小。至多 2^62 − 1 |
| `max_stream_data_window` | `std::uint64_t` | 1 MiB | 每个流的接收窗口最多可增长到的大小，规则同 `max_data_window`。至多 2^62 − 1 |
| `initial_max_streams_bidi` | `std::uint64_t` | 64 | 对端起初可打开的双向流数量（`initial_max_streams_bidi`）；每关闭一个，对端可再打开一个。至多 2^60 |
| `initial_max_streams_uni` | `std::uint64_t` | 64 | 对端起初可打开的单向流数量（`initial_max_streams_uni`），规则同上。至多 2^60 |
| `min_ack_delay` | `std::optional<std::chrono::microseconds>` | 1 ms | 通告的 `min_ack_delay`：对端据此可以要求本端更频繁或更稀疏地确认。空：不通告，对端发来 ACK_FREQUENCY 或 IMMEDIATE_ACK 即为 `PROTOCOL_VIOLATION`。须为正且至多 25 ms |
| `request_ack_frequency` | `bool` | `false` | 拥塞窗口能容纳较多包时，请通告了 `min_ack_delay` 的对端降低确认频率，见[确认频率](#确认频率) |
| `keep_alive` | `std::optional<std::chrono::milliseconds>` | 空：不保活 | 握手完成后，只要这么久没有收到对端的任何数据包就发送 PING，使空闲连接保持打开、其活动路径的 NAT 映射保持新鲜（多路径的其他路径不发送）。未得到回应的 PING 之后，直到收到数据包前不再发送新的 PING（由探测超时重传），因此对端消失时空闲超时仍会关闭连接。设置了空闲超时（取两端中较短者）时，PING 至少每半个空闲超时发送一次。须为正且至多一年 |
| `assume_peer_max_datagram_frame_size` | `std::size_t` | 0 | 对端省略参数时假定的发送帧上限，含帧头。0 表示禁用，最大 65527 |
| `max_queued_datagrams` | `std::size_t` | 128 | 每个方向可排队的消息数，范围为 1–65535 |
| `receive_overflow` | `datagram_overflow` | `drop_newest` | 接收队列满时丢弃新消息或选择 `drop_oldest` 丢弃旧消息 |
| `max_queued_datagram_bytes` | `std::size_t` | 8 MiB | 每个方向的载荷总字节上限，须为正数 |

```cpp
using namespace std::chrono_literals;

pace::quic::transport_options options{
    .versions = {pace::quic::version::v2, pace::quic::version::v1},
    .handshake_timeout = 5s,
    .idle_timeout = 2min,
    .initial_max_path_id = 2,
};
options.max_datagram_frame_size = 0; // Do not offer DATAGRAM.
// A long, fast path: let a stream carry 4 MiB per round trip.
options.initial_max_stream_data = 4 * 1024 * 1024;
options.max_stream_data_window = 16 * 1024 * 1024;
options.initial_max_data = 16 * 1024 * 1024;
options.max_data_window = 64 * 1024 * 1024;
```

HTTP/3 接受完整的 `quic::transport_options`（`http::client_options::http3_transport`、
`http3::client_options::transport` 和 `http::http3_listen_options::transport`），因此这些字段会原样传到 HTTP/3。

### 超时

协程成员不接受超时参数，适用以下三种限制：

- `transport_options::handshake_timeout` 限制 `connect`、`connect_early`、`connect_early_batch` 和 `quic::connect`
  的握手。在服务端，它从客户端的第一个 Initial 包起限制每个传入握手；握手超时的连接会被放弃，不会到达
  `accept()`。它不限制等待新对端的时间。
- `add_path`、`rebind`、`migrate` 和 `hop_ports(ports, interval)` 中的路径验证在连续三次探测超时后放弃
  （RFC 9000 第 8.2.4 节），报告 `std::errc::timed_out`，原路径仍可使用。`switch_route` 和
  `switch_ports` 不做验证。
- 其余等待（`accept()` 等待对端，探测前等待握手确认、连接 ID 或路径 ID，等待流数据、流额度或数据报）只受外层边界
  限制。可用 `with_deadline` 包装调用，或在 `with_options` 中运行；到期时抛出 `std::errc::timed_out`。

对端一直无响应时，空闲超时会关闭连接，其上挂起的操作随之失败。对端若一直让连接保持存活，却从不确认携带某个帧
（STREAM 数据、CRYPTO 数据或控制帧）的包，也无法让这个帧无限重传：该帧被判定丢失 16 次、且距其第一次丢失已过空闲超时
（空闲超时更短或为空时按 30 秒计）后，连接以 NO_ERROR 关闭，其上的操作以 `std::errc::timed_out` 失败。在有丢包的路径上，
丢包检测会在一两个往返内重传帧，几乎不可能在这么长时间里丢失这么多次。对端若一直发送自己的包却不确认本端的任何包，
也无法让连接一直存活：自上次新的确认以来，有十次探测超时之后对端都发来了自己的包，且至少一个空闲超时（至少 30 秒）
内没有新的确认时，连接以同样方式关闭。之后对端沉默的探测超时既不计数，也不中断计数。探测超时每次加倍，最多一分钟，
因此这十次至少需要约 1000 个探测超时（往返 20 ms 的路径上约一分钟），而只要对端至少每分钟发送一次，最多约十分钟。变得沉默的对端交由空闲超时处理，没有空闲超时则一直等待。接收方会在本来就要发送的包中
重复 ACK 帧，直到对端确认了携带它的包，因此丢失的 ACK 不会让对端的探测得不到应答。只逐个确认最旧未确认包的对端
如同慢速读取方一样在取得进展，不受这两个限制约束；应由应用层的发送超时（如 HTTP/3 的 `send_timeout`）处理。

```cpp
using namespace std::chrono_literals;

pace::task<void> move_to(pace::quic::connection_base& connection, pace::udp::endpoint alternate)
{
    // Also bounds the wait for handshake confirmation and a spare connection ID.
    co_await pace::with_deadline(
        pace::deadline::after(5s), connection.migrate(connection.local_endpoint(), alternate)
    );
}
```

### `token_cache`

```cpp
class token_cache
{
public:
    token_cache();
    ~token_cache();
    token_cache(const token_cache&) = delete;
    token_cache& operator=(const token_cache&) = delete;
};
```

客户端通过 NEW_TOKEN 帧收到的地址验证令牌，按服务端分别保存，使之后的连接可以省去 Retry 往返。每个令牌只用于
一个连接；服务端在每个连接上都会发送新的令牌。PACE 服务端在 2 小时内接受令牌。类型不透明，可在
连接和线程之间安全共享，最多保存 64 个令牌。`transport_options::tokens` 通过 `std::shared_ptr` 持有缓存；在多份选项中
设置同一个指针即可共享。

### `connection_base`

```cpp
class connection_base
{
public:
    std::optional<version> negotiated_version() const noexcept;
    std::optional<tls::negotiated_parameters> negotiated() const noexcept;
    transport_statistics statistics() const;
    std::optional<path_statistics> statistics(std::uint32_t path_id) const;
    bool can_update_keys() const noexcept;
    bool reset_stream_at_supported() const noexcept; // Added in 1.1.
    void update_keys();
    void rotate_connection_id();
    udp::endpoint local_endpoint() const;
    udp::endpoint remote_endpoint() const;
    std::vector<udp::endpoint> preferred_addresses() const;
    bool multipath_negotiated() const noexcept;
    void increase_max_path_id(std::uint32_t limit);
    std::vector<std::uint32_t> validated_paths() const;
    void set_path_backup(std::uint32_t path_id, bool backup = true);
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote);
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote, unsigned interface_index);
    task<void> rebind(udp::endpoint local);
    task<void> hop_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval);
    task<void> migrate(udp::endpoint local, udp::endpoint remote);
    // Added in 1.1.
    task<void> switch_route(udp::endpoint local, udp::endpoint remote, std::chrono::milliseconds linger);
    task<void> switch_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval,
                            std::chrono::milliseconds linger);
    connection_base(connection_base&&) noexcept;
    connection_base& operator=(connection_base&&) noexcept;
    ~connection_base();
    connection_base(const connection_base&) = delete;
    connection_base& operator=(const connection_base&) = delete;

    task<void> connect(udp::endpoint peer, std::string expected_name);
    task<stream> connect_early(udp::endpoint peer, std::string expected_name, std::span<const std::byte> request);
    task<std::vector<stream>> connect_early_batch(udp::endpoint peer, std::string expected_name,
                                                  std::vector<std::vector<std::byte>> requests,
                                                  early_fin end = early_fin::keep_open);
    bool resumed() const noexcept;
    bool ech_accepted() const noexcept;
    bool early_data_accepted() const noexcept;
    std::size_t max_datagram_size() const;
    void send_datagram(std::span<const std::byte> data);
    task<std::vector<std::byte>> receive_datagram();
    task<datagram_receipt> receive_datagram(std::span<std::byte> output);
    datagram_statistics datagrams() const;
    task<stream> open_stream(stream_type type = stream_type::bidirectional);
    task<stream> accept_stream();
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    std::string server_name() const;
    const crypto::certificate_chain& peer_certificates() const noexcept;
    bool is_open() const noexcept;
    void close(std::uint64_t application_error = 0) noexcept;
    std::optional<std::uint64_t> peer_transport_error() const noexcept;
    std::optional<std::uint64_t> peer_application_error() const noexcept;
};
```

客户端连接或已接受连接中与策略无关的部分。每个 `basic_connection<Policies>` 都派生自它，因此与策略无关的代码可以
接受 `connection_base&`。它只能通过 `basic_connection` 创建。只能移动。被移动后的连接只能销毁、被赋值，或调用
`context()`、`is_open()`、`negotiated()`、`server_name()` 和 `close()`。

`peer_certificates()` 在认证完成后返回对端的 DER 证书链，叶证书在前。证书链归连接所有。

- `connect(peer, expected_name)` 与 `peer` 完成握手，并按 `expected_name` 验证服务端证书；该名称与
  网络地址无关。默认将 DNS 名称作为 SNI 发送，IP 地址不发送 SNI。DNS 名称须匹配证书的 DNS 主题备用名称，IPv4 或 IPv6 字面量须匹配 IP
  主题备用名称。含 NUL 的名称和端口 0 会被拒绝；空名称同样被拒绝，除非 TLS 配置设置了
  `allow_empty_peer_name` 并配有证书固定或 `verify_peer`（此时由它们单独认证服务端），或设置了
  `insecure_skip_verify`，与 [TLS](../tls/README.zh.md) 相同。`transport_options::handshake_timeout` 和外层边界限制握手时长。
  `connect()` 失败后连接即被关闭。
- `connect_early(peer, expected_name, request)` 和 `connect_early_batch(peer, expected_name, requests, end)` 像
  `connect()` 一样建立连接，并在 0-RTT 中发送可安全重放的请求，见[传输](#传输)。
- `resumed()`、`ech_accepted()` 和 `early_data_accepted()` 分别报告握手是否恢复了会话、是否使用了 ECH、早期数据是否被接受。
- `server_name()` 返回拥有数据的 SNI 字符串。服务端取得客户端实际请求的名称，即使匹配了通配符虚拟主机也会保留原名。
  客户端取得自己发送的 SNI。接受 ECH 后，两端都取得内层名称。握手完成前、连接被移走后或没有发送 SNI 时返回空字符串。
  `tls::config::server_name` 可以单独覆盖客户端的 SNI，设为空字符串可禁止发送。证书仍按 `expected_name` 验证。
- `negotiated_version()` 返回使用中的 QUIC 版本，握手前返回 `std::nullopt`。
- `negotiated()` 返回握手完成后的 [TLS 协商参数](../tls/README.zh.md#协商参数)。TLS 版本始终为 TLS 1.3，
  结果还包含 IANA 密码套件编号和密钥交换组。会话恢复时或对端没有发送证书时，`peer_signature` 为空。
  握手完成前或连接已被移走时，`negotiated()` 返回 `std::nullopt`。
- `open_stream(type)` 打开一个流，在达到对端的流数量上限时等待。打开流本身不发送任何数据：对端在收到它的
  第一批数据或 FIN 时才看到这个流。
  PACE 分别回收双向流和单向流的名额。当对端可新开的流数降至初始额度的一半或更少，或通过
  `STREAMS_BLOCKED` 报告已用尽当前额度时，PACE 用一帧 `MAX_STREAMS` 通告已回收的名额。
- `accept_stream()` 等待对端打开的下一个流。流在其第一批数据或 FIN 到达时才可见；不同流的到达顺序不构成
  顺序保证。
- `max_datagram_size()`、`send_datagram(data)` 和 `receive_datagram()` 收发不可靠的 DATAGRAM 消息，上限和错误见
  [传输](#传输)。
- `statistics()` 返回 `transport_statistics` 快照；`statistics(path_id)` 返回一条路径的 `path_statistics`，
  路径未知、正在验证或已放弃时返回 `std::nullopt`。
- `can_update_keys()`、`update_keys()` 和 `rotate_connection_id()` 用于发起密钥更新，以及切换到对端签发的新连接 ID。
- 对端的传输参数通告了 `reset_stream_at` 后，`reset_stream_at_supported()` 为 true，此时 `stream::reset_at()`
  可以保留非零的可靠长度。
- `local_endpoint()` 和 `remote_endpoint()` 返回活动路径的本地地址和对端地址。`preferred_addresses()` 返回服务端
  经认证的首选地址，按本地地址族偏好排序。
- `multipath_negotiated()`、`increase_max_path_id(limit)`、`validated_paths()`、`set_path_backup(path_id, backup)`
  和 `add_path(local, remote[, interface_index])` 管理多路径，见[多路径协商与验证](#多路径协商与验证)。
- `rebind(local)`、`migrate(local, remote)` 和 `hop_ports(ports, interval)` 在验证新路由后迁移客户端连接；
  `switch_route(local, remote, linger)` 和 `switch_ports(ports, interval, linger)` 不经验证迁移。见
  [连接迁移与 NAT rebinding](#连接迁移与-nat-rebinding) 和[不经验证切换路由](#不经验证切换路由)。
- `selected_protocol()` 返回协商出的 ALPN 协议；握手完成前返回空字符串。
- `close()` 之后、连接失败之后、所属 context 停止之后以及被移动后，`is_open()` 为 false。
- `close(application_error)` 尽力把带 `application_error` 的 CONNECTION_CLOSE 排入发送队列。它丢弃尚未确认的输出，
  使该连接的所有流失效并唤醒它们挂起的操作。没有优雅排空。数据包在所属 context 下一次运行时才写出，因此
  `close()` 之后立即停止的 context（例如返回的 `pace::run` 入口）可能根本没有发送它，对端只能等到空闲超时。
  关闭一个已接受的连接不影响同一监听器上的其他连接。
- `peer_transport_error()` 和 `peer_application_error()` 返回对端发送的 CONNECTION_CLOSE 中的错误码；对端没有发送时
  （连接仍打开、由本端关闭、空闲超时或被重置）返回 `std::nullopt`。两者至多一个有值。
  `peer_application_error()` 是对端应用传给其 `close(application_error)` 的错误码。`peer_transport_error()` 是对端
  QUIC 协议栈给出的 QUIC 传输错误码（RFC 9000 第 20.1 节）；0x100 到 0x1ff 携带 TLS 警报。挂起的操作仍以
  `connection_aborted` 失败；之后可用这两个函数查询原因。

### `basic_connection` 与 `connection`

```cpp
template <class Policies = default_policies>
class basic_connection : public connection_base
{
public:
    basic_connection(io_context& io, const tls::config& config, const transport_options& options = {});
    basic_connection(io_context& io, const tls::config& config, typename Policies::packet_transform transform,
                     const transport_options& options = {});
    basic_connection(io_context& io, const tls::config& config, io::injected port,
                     const transport_options& options = {})
        requires injected_io<Policies>;
    basic_connection(io_context& io, const tls::config& config, io::injected port,
                     typename Policies::packet_transform transform, const transport_options& options = {})
        requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
        requires injected_io<Policies>;
    typename Policies::congestion_control& congestion(std::uint32_t path_id = 0);
};

using connection = basic_connection<>;
```

客户端连接，或由 `basic_listener::accept()` 返回的连接，其传输行为由 `Policies`（一个 [`policy_set`](#策略)）决定。
其余成员与 `connection_base` 相同。

- `basic_connection(io, config, options)` 在 `io` 上创建一个尚未连接的客户端，绑定到临时 UDP 端口；`config` 未设置
  ALPN 时使用 `{"pace-quic"}`。`config` 必须是客户端 TLS 配置。两份配置都会被复制。其他构造函数还接受包变换、
  应用持有的端口或两者。
- `inject(payload, peer, info)` 把应用持有的端口收到的一个数据报交给连接。
- `congestion(path_id)` 返回路径 `path_id`（默认路径 0）的拥塞控制器，例如用 `cc::select::use<>()` 选择算法。
  之后新增的路径从默认构造的控制器开始，因此要对所有路径生效，应在策略中选择算法。路径未通过验证时抛出
  `std::invalid_argument`：路径未知或已放弃，或仍在验证中（此时它还没有控制器）。
  引用何时失效见[生命周期与所有权](#生命周期与所有权)。

### `stream`

```cpp
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    ~stream();
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    std::uint64_t id() const noexcept;
    bool received_early_data() const noexcept;
    bool is_unidirectional() const noexcept;
    bool is_local() const noexcept;
    io_context& context() const noexcept;
    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    void close() noexcept;

    task<void> drain();
    task<void> drain_to(std::uint64_t max_pending);
    void finish_write();
    void stop_sending(std::uint64_t application_error = 0);
    void reset(std::uint64_t application_error = 0) noexcept;
    void reset_at(std::uint64_t application_error, std::uint64_t reliable_size); // Added in 1.1.
    std::optional<std::uint64_t> peer_reset() const noexcept;
    std::optional<std::uint64_t> peer_stop() const noexcept;
};
```

**`close()` 是中止式的。**`stream::close()` 等于 `reset(0)`，不是优雅结束：它放弃两个方向，并丢弃对端尚未确认的
所有已写入字节。按 `pace::byte_stream` 编写、在完成时调用 `close()` 的通用代码会截断 QUIC 流。要让全部数据送达，
应先调用 `finish_write()`（或 `shutdown_write()`），再 `co_await drain()`，并在释放句柄前读到对端的 FIN。

连接中的一个流。只能移动。流句柄会让其连接的状态保持存活。`quic::stream` 是一个
[`pace::byte_stream`](../net/README.zh.md#byte_stream)：它以 `std::byte` span 读写（文本经过
[`pace::as_bytes` 和 `pace::as_writable_bytes`](../net/README.zh.md#as_bytesas_writable_bytes-与-as_string_view)），
`tls::stream` 也可以运行在双向的 `quic::stream` 之上。所有策略集使用同一个流类型。

- `id()` 是 QUIC 流 ID，被移动后的流返回 0；`is_unidirectional()` 和 `is_local()`（由本端打开）由它推导。
  `context()` 是所属的 `io_context`，被移动后的流仍会报告它。
- `received_early_data()` 在对端通过 0-RTT 包在该流上交付了字节时为 true。
- `read_some(buffer)` 等待至少一个字节并返回读到的字节数。只有在对端 FIN 时，或缓冲区为空时立即返回 0。流被
  重置或连接失败是错误，而不是返回 0。
- `write_all(bytes)` 在传输层接受了全部字节后完成，必要时施加流量控制背压。这并不表示对端已收到或确认。字节
  是借用的：在任务完成前保持其有效。
- `shutdown_write()` 是 `pace::byte_stream` 所要求形式的 `finish_write()`：排入 FIN 并立即完成。
- `close()` 是 `pace::byte_stream` 所要求形式的 `reset()`（应用错误码为 0）：立即放弃两个方向，丢弃对端尚未确认的
  已写入数据，并唤醒挂起的操作。它不是优雅关闭，见上面的说明。对被移动后的流不做任何事。
- `drain()` 等待对端确认已排队的流数据。FIN 单独跟踪。
- `drain_to(max_pending)` 等到连续确认位置之后的正文不超过指定字节数。这包括尚未发送的数据和确认缺口之后
  已收到 ACK 的数据。传入零等同于 `drain()`。取消等待不会重置流，发送方向被重置时等待会取消。
  例如，单个写入者每次最多写入 128 KiB，写入前调用 `co_await stream.drain_to(128 * 1024)`，
  即可将积压限制在 256 KiB 以内。该操作不预留空间，也不改变流控、拥塞控制或流调度策略。
- 对新发送的 1-RTT STREAM 帧，每条流最多占用八个就绪位置。每发出一帧，该流积压的下一帧排到就绪队列末尾。
  这让短流和 DATAGRAM 可以穿插发送。流内顺序、重传优先级以及流和连接的字节限额保持不变。
  多条流占满就绪队列时，前两个 DATAGRAM 可以在八帧之后获得发送机会，后续数据报排到队尾。
  这保留了数据报的排队顺序，但不保证可靠送达。
  轮转按帧进行，不保证等带宽，也不为新流预留流控额度。
- `finish_write()` 在发送方向上排入 FIN，接收方向仍可使用。
- `stop_sending(application_error)` 排入 STOP_SENDING，丢弃未读数据并归还连接流控额度。双向流仍可写入并调用
  `finish_write()`。正在等待的 `read_some()` 和后续读取均抛出错误码为 `std::errc::operation_canceled` 的
  `std::system_error`。首次调用决定错误码，重复调用没有效果。若已收到 FIN 或重置，调用不影响缓冲数据及重置要求
  可靠交付的前缀。在只发送的单向流上调用会抛出 `std::logic_error`。
- `reset(application_error)` 以 `application_error` 放弃该流，并唤醒其挂起的操作。即使对端已经发送 FIN 且应用仍保留
  流句柄，也会立即丢弃未读数据，并返还这些数据占用的连接流控额度。它还会丢弃对端尚未确认的已写入数据：
  RESET_STREAM 之后不再发送或重传任何 STREAM 帧，该流占用的连接发送缓冲区立即释放。数据和 FIN 都已被确认的发送方向
  已经完成，不会被重置。
- `reset_at(application_error, reliable_size)` 只放弃发送方向，但仍交付其前 `reliable_size` 个字节：即 RESET_STREAM_AT
  帧（[draft-ietf-quic-reliable-stream-reset-11](https://www.ietf.org/archive/id/draft-ietf-quic-reliable-stream-reset-11.html)）。
  这些字节会一直重传到被确认，对端先读到它们，然后才看到重置；超出部分的已写入数据被丢弃，其占用的发送缓冲区立即释放。
  接收方向仍可使用，写入以 `operation_canceled` 失败。之后的调用只能调低 `reliable_size`；`reset()` 或对端的
  STOP_SENDING 会把它降为 0。`reliable_size` 为 0 时发送 RESET_STREAM。`reliable_size` 超过已写入字节数时抛出
  `std::invalid_argument`，在单向流的只接收端调用抛出 `std::logic_error`，对端未通告 `reset_stream_at`
  （`connection_base::reset_stream_at_supported()`）而 `reliable_size` 非零时抛出
  `std::system_error(operation_not_supported)`。PACE 总会通告该参数：对端的 RESET_STREAM_AT 先把可靠部分交给
  `read_some()`，之后 `peer_reset()` 才报告错误码，读取随即失败。
- `peer_reset()` 返回对端放弃其发送方向时 RESET_STREAM 中的应用错误码，`peer_stop()` 返回对端拒绝继续接收数据时
  STOP_SENDING 中的应用错误码；在相应的帧到达前各自为 `std::nullopt`。前者之后的读取和后者之后的写入以
  `operation_canceled` 失败。
- 析构函数释放句柄而不等待。调用过 `finish_write()` 时，只要连接保持打开，已排队的数据仍会送达；未调用
  `finish_write()` 时，流的两个方向都以错误码 0 重置，未确认的数据与 `reset()` 一样被丢弃。

读取单向流的只发送端、写入其只接收端以及在 `finish_write()` 之后写入都是错误。被移动后的流只能销毁、被赋值，
或调用 `context()` 和 `close()`。

`reset(application_error)` 可在流的两个方向发送应用错误码。

### `listener_base`

```cpp
class listener_base
{
public:
    ~listener_base();
    listener_base(const listener_base&) = delete;
    listener_base& operator=(const listener_base&) = delete;

    udp::endpoint set_preferred_address(udp::endpoint local);
    udp::endpoint add_port(udp::endpoint local);
    udp::endpoint local_endpoint() const;
    io_context& context() const noexcept;
    bool is_open() const noexcept;
    void close() noexcept;
};
```

监听器中与策略无关的部分：接受 QUIC 连接的已绑定 UDP 套接字。每个 `basic_listener<Policies>` 都派生自它。
不可复制，也不可移动；必须比其接受的连接活得更久。

- `set_preferred_address(local)` 绑定第二个指定地址的 UDP 端口，并在之后的握手中将其通告为首选地址，返回绑定的地址。
  见[连接迁移与 NAT rebinding](#连接迁移与-nat-rebinding)。
- `add_port(local)` 绑定另一个为该监听器供数的 UDP 套接字（包括新的握手），返回其地址；见
  [连接迁移与 NAT rebinding](#连接迁移与-nat-rebinding)。
- `local_endpoint()` 返回第一个套接字绑定的地址；端口为 0 时返回系统选定的端口。
- `close()` 之后、引擎失败之后以及所属 context 停止之后，`is_open()` 为 false。
- `close()` 取消挂起的 `accept()`，并使该监听器上接受的所有连接失效。析构函数会调用它。

### `basic_listener` 与 `listener`

```cpp
template <class Policies = default_policies>
class basic_listener : public listener_base
{
public:
    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   const transport_options& options = {});
    basic_listener(io_context& io, const tls::config& config, io::injected port,
                   const transport_options& options = {})
        requires injected_io<Policies>;
    basic_listener(io_context& io, const tls::config& config, io::injected port,
                   typename Policies::packet_transform transform, const transport_options& options = {})
        requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
        requires injected_io<Policies>;

    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   typename Policies::connection_id issuer, const transport_options& options = {});
    basic_listener(io_context& io, udp::endpoint local, const tls::config& config,
                   typename Policies::connection_id issuer, typename Policies::packet_transform transform,
                   const transport_options& options = {});

    task<basic_connection<Policies>> accept();
};

using listener = basic_listener<>;
```

已接受的连接使用 `Policies` 的监听器。其余成员与 `listener_base` 相同。

- `basic_listener(io, local, config, options)` 立即绑定 `local` 并开始接收。`config` 必须提供服务端证书。两份配置
  都会被复制。IPv6 端点以仅 IPv6 方式绑定。其他构造函数用应用持有的端口代替 `local`，或额外接受连接 ID 签发器、
  包变换，也可以组合使用。
- `inject(payload, peer, info)` 把应用持有的端口收到的一个数据报交给监听器。
- `accept()` 返回下一个已完成握手的连接；等待新对端的时间只受外层边界限制。监听器并发执行握手，因此缓慢或
  沉默的对端不会拖延排在其后的连接；失败或超时的握手（证书、ALPN 或超时）不会到达 `accept()`。同时只能有一个
  `accept()`。
- 监听器最多同时持有 256 个进行中的握手，以及 256 个尚未被 `accept()` 取走的已完成连接。当来自未验证地址的
  进行中握手达到 64 个，或任一上限已满时，新客户端会先收到 Retry 以验证地址，与 `require_retry` 对每个客户端的
  做法相同。地址已验证但仍无空位的客户端会收到 CONNECTION_REFUSED；但如果持有最多握手的地址组（一个 IPv4 地址
  或一个 IPv6 /64）比该客户端所在地址组接纳后的数量还多，则关闭该组最早的握手来腾出空位。
- 在客户端地址通过验证之前失败的握手至多得到一个 CONNECTION_CLOSE，不留下关闭状态。其他已关闭的连接在三个探测
  超时内保留关闭状态，每个监听器最多 4,096 个；超出此数时，以及连接已空闲超时而应用仍持有句柄时，对端之后发来的
  包会收到无状态重置。该上限限制的是内存而不是服务：先验证地址再关闭的客户端，或探测超时很长的对端，可以在这段
  时间内把它占满，期间关闭的连接退回到无状态重置。
- 监听器处理数据报时，连接 ID 签发器或包变换抛出的异常只会丢弃该数据报。监听器继续运行。

### `listener_group_options` 与 `worker_routing`

```cpp
enum class worker_routing { kernel, forwarding };

struct listener_group_options
{
    bool kernel_routing = true;
    bool single_socket = false;
    bool balance_initial = false;
};
```

| 字段 | 默认值 | 含义 |
|:--|:--|:--|
| `kernel_routing` | `true` | Linux：加载把数据报引到其工作线程套接字的 eBPF 程序。为 false 时在进程内转交 |
| `single_socket` | `false` | 只在第一个工作线程上绑定一个套接字，由它替所有工作线程收发。没有 `SO_REUSEPORT` 时（Windows）总是如此 |
| `balance_initial` | `false` | Linux 内核路由生效时，按连接数分配客户端发起的新握手 |

启用后，如果客户端的目标连接 ID 没有指定工作线程，监听器组优先选择分配到的连接较少的线程。
负载相同时保留收到首包的线程。排队中的握手也计入负载，同一个初始 ID 的重传和后续 0-RTT 数据
交给同一个线程。首批数据报可能经过进程内转交，已建立的连接不会迁移。该策略按连接数计量，
不考虑流量和 CPU 占用。使用单套接字或内核路由不可用时，保留原有分配方式。

`worker_routing::kernel`：由 eBPF 程序引导数据报（它无法定位的数据报仍会转交）。
`worker_routing::forwarding`：由收到数据报的工作线程转交给拥有者。

### `listener_group_base`

```cpp
class listener_group_base
{
public:
    ~listener_group_base();
    listener_group_base(const listener_group_base&) = delete;
    listener_group_base& operator=(const listener_group_base&) = delete;

    std::size_t size() const noexcept;
    udp::endpoint local_endpoint() const;
    worker_routing routing() const noexcept;
    std::string routing_diagnostic() const;
    std::uint64_t forwarded_datagrams() const noexcept;
    std::uint64_t dropped_datagrams() const noexcept;
};
```

监听器组中与策略无关的部分。不可复制或移动。所有成员都是线程安全的。

- `size()` 是工作线程数，每个工作线程一个监听器。
- `local_endpoint()` 返回绑定的地址；端口为 0 时返回系统选定的端口。
- `routing()` 报告数据报如何到达其工作线程；`routing_diagnostic()` 说明内核为何不做路由（例如
  `eBPF socket selection unavailable, datagrams are forwarded in the process: bpf(BPF_MAP_CREATE): Operation not
  permitted`），由内核路由时为空字符串。
- `forwarded_datagrams()` 统计一个工作线程收到后转交给另一个工作线程的数据报，`dropped_datagrams()` 统计在工作
  线程之间丢失的数据报：某工作线程的转交队列已满，或中继工作线程的数据包遇到单套接字已关闭。

### `basic_listener_group` 与 `listener_group`

```cpp
template <class Policies = default_policies>
class basic_listener_group : public listener_group_base
{
public:
    basic_listener_group(runtime& workers, udp::endpoint local, const tls::config& config,
                         const transport_options& options = {}, const listener_group_options& group = {});
    basic_listener_group(runtime& workers, udp::endpoint local, const tls::config& config,
                         typename Policies::connection_id issuer, const transport_options& options = {},
                         const listener_group_options& group = {});

    basic_listener<Policies>& operator[](std::size_t worker);
};

using listener_group = basic_listener_group<>;
```

- 构造函数在 `workers` 的每个工作线程上绑定 `local`（由第一个工作线程解析端口 0）并开始接收；见[监听器组](#监听器组)。
  两份配置都会复制；每个工作线程复制一份 `issuer`。应在 runtime 未运行时构造和销毁监听器组：`run()` 之前，以及它
  返回之后；销毁监听器组会关闭所有监听器。`Policies::packet_io` 必须是 `io::udp_socket`（否则编译失败）。工作线程多于 256 个或连接 ID 长于 19 个
  八位组时抛出 `std::invalid_argument`，绑定失败时抛出 `std::system_error`。
- `operator[](worker)` 返回工作线程 `worker` 的监听器，即一个具备全部成员的 `basic_listener<Policies>`，只能在
  `workers.context(worker)` 上使用。`worker >= size()` 时抛出 `std::out_of_range`。

### 统计

```cpp
enum class ecn_state { idle, testing, unknown, capable, failed };

struct path_statistics
{
    std::uint32_t path_id{};
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    std::size_t path_mtu{};
    ecn_state ecn{};
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    bool local_backup{}, peer_backup{};
};

struct transport_statistics
{
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    std::size_t path_mtu{};
};
```

`statistics()` 返回的快照。窗口和在途量以字节计，发送速率以字节每秒计，`path_mtu` 以 UDP 载荷字节计。
`transport_statistics` 报告活动路径的 RTT、拥塞和 MTU，以及所有路径的流量总和。`path_statistics` 报告一条路径，
包括本端（`local_backup`）和对端（`peer_backup`）通告的备用状态。`ecn_state` 遵循 RFC 9000 第 13.4.2 节：
尚未发送带标记的包时为 `idle`，带标记的包等待对端计数时为 `testing`，确认中尚无法判断标记是否到达时为 `unknown`，
验证通过后为 `capable`，停用标记后为 `failed`。所有成员均值初始化。

## 策略

策略集是一个结构体，其成员类型决定 `basic_connection` 和 `basic_listener` 的传输行为。从 `default_policies` 派生并
替换需要的成员即可。使用 `default_policies` 以外的策略集构造或使用连接和监听器的翻译单元需要包含
`<pace/quic/custom_policies.hpp>`。

```cpp
struct default_policies
{
    using congestion_control = cc::cubic;
    using packet_transform = transform::identity;
    using packet_io = io::udp_socket;
    using connection_id = cid::random;
    using path_control = path::standard;
    using scheduler = sched::min_rtt;
    using tracer = trace::none;
};
```

| 成员 | 概念 | 默认值 | 要求 |
|:--|:--|:--|:--|
| `congestion_control` | `cc::controller` | `cc::cubic` | 可默认构造；有接受 `const cc::sample&` 的 `on_packet_sent`、`on_ack`、`on_loss` 和 `on_persistent_congestion`，以及返回 `std::uint64_t` 的 `const` 成员 `congestion_window()` 和 `pacing_rate()` |
| `packet_transform` | `datagram_transform` | `transform::identity` | 可复制；有 `bool encode(std::vector<std::byte>&)` 和 `bool decode(std::vector<std::byte>&)` |
| `packet_io` | `datagram_port` | `io::udp_socket` | `io::injected`，或形如 `udp::socket` 的套接字类型 |
| `connection_id` | `connection_id_generator` | `cid::random` | 可复制；有返回 `std::vector<std::byte>` 的 `const` `operator()` |
| `path_control` | `path_policy` | `path::standard` | 可默认构造；有与 `path::standard` 签名相同的 `accept`、`initially_backup` 和 `abandon_after_pto` |
| `scheduler` | `path_scheduler` | `sched::min_rtt` | 可默认构造；`operator()` 接受 `std::span<const sched::path_candidate>` 并返回路径 ID |
| `tracer` | `packet_tracer` | `trace::none` | 可默认构造；有 `packet(bool outgoing, std::size_t size)` |

七个成员都满足各自的概念时，`quic::policy_set<P>` 成立。`P::packet_io` 为 `io::injected` 时，`quic::injected_io<P>`
成立，启用注入端口的构造函数和 `inject()`。`basic_connection` 和 `basic_listener` 实例化时逐个成员用 `static_assert`
检查策略集的每个成员的每项要求，因此错误的策略在编译期以一条消息失败，消息会指出成员及其缺少的签名，例如
`QUIC scheduler: needs an operator()(std::span<const sched::path_candidate>) returning the std::uint32_t ID of one
candidate`；缺少的成员类型也会被点名（`QUIC policies: missing member type ...`）。仍声明成员 `trace` 的策略集会被拒绝，
消息提示改用 `tracer` 和 `transport_options::qlog`。不会悄悄回退到默认策略。[定制点](../customization-points.zh.md)
给出了每个成员的最小实现。

### 拥塞控制

每条路径默认构造一个控制器，所有调用都在连接的 context 上执行。以下可选成员在存在时会被检查，签名不符时编译失败：

- `void on_ecn_ce(const cc::sample&)` 接收 ECN 拥塞信号；未实现时改为调用 `on_loss`。
- `void reset_path()` 在路径的对端地址改变时调用；未实现时用一个默认构造的控制器替换原控制器。
- `std::string_view state_name(cc::clock::time_point sent) const` 给出 qlog 为某个包记录的状态名。

每个事件传入一个 `cc::sample`；`cc::clock` 是 `std::chrono::steady_clock`。

| 字段 | 含义 |
|:--|:--|
| `now` | 事件发生的时间 |
| `sent` | 相关包的发送时间；ECN 和持续拥塞事件为其中最新的包 |
| `bytes` | 包的字节数；ECN 和持续拥塞事件为 0 |
| `in_flight` | 事件发生后该路径的在途字节数 |
| `delivered` | 确认事件：该路径已交付的总字节数，包括本包 |
| `delivered_at_send` | 确认事件：发送本包时的 `delivered` |
| `delivery_rate` | 确认事件：本包在途期间每秒交付的字节数 |
| `rtt`、`latest_rtt` | 确认事件：平滑 RTT 和最近 RTT；其他事件为 333 毫秒，即 RFC 9002 的初始 RTT |
| `ecn` | 确认事件和 `on_ecn_ce`：相对路径基线、已验证的 ECT(0)、ECT(1) 和 CE 计数 |
| `application_limited` | 确认事件：发送本包时发送端是否受应用限制 |
| `fresh_rtt` | 仅用于 `on_ack`。本包提供了一次新的 RTT 测量时为真。手动构造独立样本时默认为真。 |

每个事件都设置 `now`、`sent`、`bytes` 和 `in_flight`；除确认事件外，其他字段保持默认值。

一个 ACK 可以触发多次 `on_ack`，每次分别统计对应包的字节数。只有该 ACK 中包号最大的包首次获确认时，
才可能提供新的 RTT 样本（[RFC 9002 第 5.1 节](https://www.rfc-editor.org/rfc/rfc9002.html#section-5.1)）。
CUBIC 在慢启动期间判断时延是否持续上升时，只计入这次测量。

路径的在途字节归零后，下一次发送会为整批包重新计时，避免换向后的速率样本计入空闲时间。
一个包合并发送了队列中的全部帧时，发送端仍然受应用限制。BBRv1 在启动阶段判断带宽是否停止增长时，
只统计不受应用限制的新轮次，并要求确认前的在途字节数或自发包以来的交付字节数至少达到 4,800。
BBRv1 只用含有效交付速率样本的最近十轮估算带宽峰值。应用受限时的较低速率不会淘汰旧峰值。
每轮的第一个有效 ACK 才会推进一次估计窗口，即使它之前已收到同轮的其他 ACK。

CUBIC 在慢启动中比较相邻发送轮次的最小 RTT。一轮中确认至少八个包后，若最小 RTT 的增量达到上一轮
最小值的八分之一（阈值限制在 4 至 16 ms），本轮余下时间按原来四分之一的速度增大窗口。最小 RTT
回落时恢复正常增长，否则从下一轮开始进入拥塞避免。进入拥塞避免后，如果在途数据不足窗口的一半，
窗口不再增长。若平滑 RTT 相比排队前的最小值增加了超过该最小值与 50 ms 中的较大者，且窗口已达到
上次峰值，则暂停三次函数的计时，保留 Reno 增长。如果至少十秒且至少三个平滑 RTT 都未用到窗口的一半，
在途数据清空后，下一批数据最多从初始窗口开始。零星的小响应无法一直保留大窗口。

普通丢包时，CUBIC 将窗口降至原来的 70%，下限按当前拥塞避免周期采用的报文段大小计算，
为两个报文段留出空间。这样，路径支持更大的数据报时，窗口仍能容纳两个完整包。
丢包不会增大窗口。发生持续拥塞时，窗口仍重置为 2400 字节。

BBRv1 的包守恒阶段只覆盖触发恢复的那批在途数据。
后续丢包仍扣减窗口，但不会推迟这一阶段的结束。

PACE 提供 `cc::cubic`（RFC 9438）、`cc::new_reno`（RFC 9002 第 7 节）和 `cc::bbr_v1`（BBR 第 1 版）。
`cc::select<Algorithms...>` 持有其中一种算法（默认为第一种），并把所有钩子转发给它。
`use<Algorithm>(args...)` 用 `args` 构造新算法替换当前算法并返回它。`reset_path()` 重置当前算法并保留选择。
`state_name(sent)` 返回当前算法的状态名，算法没有状态名时返回空字符串；对未实现 `on_ecn_ce` 的算法，`on_ecn_ce` 回退到 `on_loss`。

### 包变换、包 I/O 与连接 ID

`transform::identity` 原样收发数据报。`datagram_transform` 就地改写每个发出（`encode`）和收到（`decode`）的
UDP 载荷；返回 false 会丢弃该包。连接或监听器的每个套接字持有各自的副本。

`io::udp_socket` 即 `udp::socket`，由连接或监听器绑定并持有。其他套接字类型满足 `datagram_port` 的条件是：可由
`io_context&` 和本地 `udp::endpoint` 构造，并提供返回 `task<udp::datagram>` 的 `receive_from(std::span<std::byte>)`、
返回 `task<std::size_t>` 的 `send_to(std::span<const std::byte>, udp::endpoint)`、`local_endpoint()` 和 `close()`。
`local_endpoint()` 只在构造后立即读取一次，因此届时就必须返回绑定的地址。

```cpp
namespace pace::quic::io
{
struct injected
{
    using sender = std::function<task<std::size_t>(std::span<const std::byte>, udp::endpoint, udp::packet_info)>;
    udp::endpoint local;
    sender send;
    bool supports_ecn{}, dont_fragment{};

    static injected share(udp::socket& socket);
    udp::endpoint local_endpoint() const;
    void close() noexcept;
    task<std::size_t> send_to(std::span<const std::byte> data, udp::endpoint peer, udp::packet_info info = {});
};
}
```

`io::injected` 是应用持有的 UDP 端口。`local` 是端口绑定的地址，端口号不能为 0；`send` 发送一个数据报并返回已发送的
字节数，在其任务完成前借用载荷。`supports_ecn` 表示 `send` 会遵循 `packet_info::ecn`，`dont_fragment` 表示端口设置了
禁止分片，从而启用路径 MTU 探测。`send` 为空或端口为 0 时，构造函数抛出 `std::invalid_argument`。`share(socket)` 让
已绑定的 `udp::socket` 与所属 context 上的应用发送共用，见[与应用共用 UDP 套接字](#与应用共用-udp-套接字)。
`send_to` 通过 `send` 发送，部分写入时抛出 `io_error` 的 `std::system_error`。应用在所属 context 上把收到的数据报交给
`inject()`。

`cid::random` 签发随机的 12 字节连接 ID。`connection_id_generator` 每次调用返回 1 到 20 字节的新连接 ID；同一监听器的
所有 ID 长度必须相同。`cid::quic_lb` 签发可路由的 ID，见[可路由连接 ID](#可路由连接-id)。

### 路径与调度

`path::standard` 是默认路径策略。从它派生可以只替换一个钩子并保留其余钩子：

- `bool accept(const udp::endpoint& local, const udp::endpoint& remote) const` 决定是否使用某条路径；传输层仍会验证
  该路径。默认接受所有路径。
- `bool initially_backup(std::uint32_t path_id, const udp::endpoint& local, const udp::endpoint& remote) const`
  决定新的多路径路径是否以备用状态开始。默认返回 false。
- `bool abandon_after_pto(std::uint32_t path_id, unsigned consecutive) const` 决定多路径路径连续 `consecutive` 次
  探测超时未获确认后是否放弃。默认在三次后放弃。

调度器以 `std::span<const sched::path_candidate>`（从不为空）接收下一个包的候选路径，并返回其中一条的 ID。
`path_candidate` 包含路径 `id`、`smoothed_rtt`、`ready_at`（零值 `cc::clock::time_point` 表示现在即可发送）和 `backup`。
候选路径是已验证且有可用连接 ID 的路径。`sched::min_rtt` 先选可用路径而非备用路径，再选最早可发送的，最后选 RTT 最低的。
`sched::primary_backup` 在编号最小的可用路径上发送，只有没有可用路径时才使用备用路径。

### 包跟踪

`packet_tracer` 在每个数据报发出（`outgoing` 为 true）或收到时被同步调用，参数是其字节数。默认的 `trace::none`
不记录任何内容。qlog 不是策略：请设置 `transport_options::qlog`。

```cpp
namespace pace::quic::trace
{
class qlog
{
public:
    using writer = std::function<void(std::string_view)>;
    using writer_factory = std::function<writer(std::string_view filename)>;
    using stream_factory = std::function<std::shared_ptr<std::ostream>(std::string_view filename)>;

    qlog() = default;
    explicit qlog(writer_factory open);
    static qlog directory(std::filesystem::path directory);
    static qlog streams(stream_factory open);
    writer open(std::string_view filename) const;
};
}
```

`trace::qlog` 是 qlog 的输出目标。每条连接打开一个独立的写入函数，它在连接的 IO 上下文中同步执行，每次调用写入一条
JSON-SEQ 记录；`std::string_view` 仅在该次调用期间有效。写入函数抛出异常后，该连接停止输出日志。

- `qlog()` 在环境变量 `QLOGDIR` 已设置且非空时，为每条连接在该目录中写入一个文件。
- `qlog(open)` 为每条连接调用一次 `open`，参数是建议文件名；返回空写入函数可以跳过该连接。
- `directory(path)` 为每条连接在 `path` 中写入一个文件，该目录必须已存在。文件已存在或无法创建时跳过该连接。
- `streams(open)` 为每条连接写入一个新的流，例如用 `std::ostringstream` 在内存中保存日志；返回空指针时跳过该连接。
- `open(filename)` 返回一条连接的写入函数；不应写入时为空。

## 函数

```cpp
listener listen(io_context& io, udp::endpoint local, const tls::config& settings,
                const transport_options& options = {});
listener listen(udp::endpoint local, const tls::config& settings, const transport_options& options = {});
```

绑定一个监听器，与 `listener` 构造函数完全相同。第二种形式使用当前 context，必须在运行中的 `io_context` 内调用。

```cpp
task<connection> connect(io_context& io, tls::config settings, udp::endpoint peer, std::string expected_name,
                         transport_options options = {});
task<connection> connect(tls::config settings, udp::endpoint peer, std::string expected_name,
                         transport_options options = {});
```

创建客户端 `connection` 并完成 `connection::connect()`。任务持有自己的配置。`options.handshake_timeout` 限制握手。
第二种形式使用当前 context。

[`<pace/net/stream_io.hpp>`](../net/README.zh.md#函数) 中的流辅助函数（`pace::write`、`pace::read_exact`）同样接受
`quic::stream`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 无效参数：非法的 ALPN 标识符或过大的 ALPN 列表、空的或含 NUL 的名称、端口 0、流类型、无效的 `transport_options` 值（创建连接或监听器时）、未知、验证中或已放弃的路径 ID、无效的端口跳变计划、为负的路由保留时间或无效的 QUIC-LB 配置 | `std::invalid_argument` |
| 同类操作重叠、从其他 context 调用、握手前操作、流方向错误、FIN 之后写入、在服务端迁移、第二次设置首选地址、为监听器组中的监听器设置首选地址 | `std::logic_error` |
| 握手超时、路径验证在三次探测超时后放弃、对端始终不确认某个帧或任何包（见[超时](#超时)）、外层截止时间到达 | `std::system_error`，`std::errc::timed_out` |
| 连接、监听器或 context 已关闭或停止；取消 | `std::system_error`，`std::errc::operation_canceled` |
| 对端关闭连接、空闲超时 | `std::system_error`，`std::errc::connection_aborted` |
| TLS 或 QUIC 失败：证书不受信或不匹配、没有共同 ALPN、协议违规，或路径无法承载 1,200 字节的数据报 | `std::system_error`，`std::errc::protocol_error` |
| DATAGRAM 发送或接收未启用、未协商多路径、对端禁止迁移、注入端口需要第二个套接字 | `std::system_error`，`std::errc::operation_not_supported` |
| DATAGRAM 超过 `max_datagram_size()` | `std::system_error`，`std::errc::message_size` |
| DATAGRAM 发送队列已满 | `std::system_error`，`std::errc::no_buffer_space` |
| 路径策略拒绝路径 | `std::system_error`，`std::errc::permission_denied` |
| 路径 ID 耗尽 | `std::system_error`，`std::errc::no_space_on_device` |
| UDP 套接字失败；对端尚未应答时网络或主机不可达 | 带系统错误码的 `std::system_error` |

不满足 `policy_set` 的策略集是编译期错误，而不是异常。

共享 UDP 引擎内部的失败会关闭该引擎，并报告给其上的每个操作。服务端应在 `accept()` 和每个连接的处理周围捕获
单个对端的错误，以免一个对端影响无关的任务。

只反映当时网络或主机缓冲区状况的发送错误（`ENOBUFS`、`ENETUNREACH`、`EHOSTUNREACH`、`EHOSTDOWN`、`ENONET`、
`ENETDOWN`、`EADDRNOTAVAIL`、`EPERM`、`ECONNREFUSED` 及其 Windows 对应错误）不会关闭已建立的连接。该数据报按丢失处理：它的帧会重新发送，
先等待 1 ms，发送持续失败时每次等待加倍，最长 128 ms；连接的去留由探测超时和空闲超时决定。在客户端，如果对端
尚未有任何应答时出现这类错误（缓冲区不足除外），`connect()` 立即以该错误失败，与 TCP 连接一样。客户端唯一的套接字
上出现的其他发送错误会关闭连接，其操作报告该错误，而不是 `operation_canceled`。如果套接字在约 1.3 秒内持续以过大
为由拒绝不超过 1,200 字节的数据报，说明该路径无法承载 QUIC，连接以 NO_VIABLE_PATH（`protocol_error`）关闭。

存在多条已验证的多路径时，退避和 1.3 秒的上限只属于出错的那条路径。它退避期间调度器会跳过它，其他路径继续发送；
无法承载 1,200 字节的路径会被放弃，而不是关闭连接。缓冲区不足以外的发送错误会立即放弃该路径，并把它的数据转移到
其他路径。

## 线程与并发

- 所有成员都在运行所属 `io_context` 的线程上执行；从其他地方调用会抛出
  `std::logic_error`。句柄的构造和析构也应在该线程上进行，或在 context 未运行时进行。
- 每个流同时最多有一个读和一个写。每个连接同时最多有一个 `connect()`、一个打开和一个接受操作。每个监听器同时
  最多一个 `accept()`。同类的第二个操作会抛出 `std::logic_error`。
- 一次流写入可将数据拆成多个帧入队，写入量受流与连接的流量控制额度以及本地缓冲区剩余空间限制。较大的写入可利用队尾已有帧留下的包内空间。
- 不同的流相互独立地并发推进。一个监听器的所有连接以及一个连接的所有流共享同一个 UDP 套接字。
- QUIC 使用 PACE UDP 和可取消的 `io_context` 定时器。在 Linux 上，原生 UDP 端口使用
  `sendmmsg` 和 `recvmmsg` 批量收发，并尝试启用 UDP 分段和合并。一次系统调用最多提交 64 个数据报，分为至多 8 组。每组内的对端、源地址和 ECN 标记
  相同，各数据报均不超过当前路径 MTU。除最后一个数据报可以较短外，其余数据报等长。如果排队期间路径 MTU 降低，超长数据包由丢包恢复重新组包。
  PMTU 探测包单独发送。发送节奏允许且拥塞窗口足够时，探测包可以排在待发数据后面。
  在流的 `drain()` 中刷新队列出错时，连接会失败并唤醒其等待者。可以设置 `PACE_QUIC_UDP=mmsg` 仅使用批处理，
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
- 策略钩子（拥塞控制器、路径策略、调度器、跟踪器、包变换、连接 ID 签发器）和 qlog 写入函数都在所属 context 上同步执行。
  UDP 写入前会为排队的数据包复查拥塞窗口。此时若拥塞控制器抛出标准异常，对应连接会失败，等待流操作的协程被唤醒后会收到连接错误。
  同一套接字仍可为其他连接发送数据。`token_cache` 可以跨 context 共享。
- 监听器组的各监听器在各自的工作线程上运行。属于另一个工作线程连接的数据报只经由该工作线程的队列跨线程传递，队列最多
  4,096 个数据报；超出时数据报丢失，如同套接字缓冲区已满。

## 生命周期与所有权

- `io_context` 必须比其上的所有监听器、连接和流活得更久。
- `stream` 持有其连接状态的共享引用，连接持有其 UDP 引擎的共享引用。因此销毁 `connection` 对象不会使其流失效。
  传输层随最后一个句柄释放；如果需要保证送达，在释放前用 `co_await stream.drain()` 等待确认，并保持连接打开直到
  对端完成。未调用 `finish_write()` 就销毁的流，两个方向都以错误码 0 重置。
- `connection::close()` 使该连接的所有流失效。`listener::close()` 和监听器的析构函数使其上接受的所有连接失效，
  因此在这些连接使用期间要保持监听器存活。
- `congestion(path_id)` 返回的引用在以下情况失效：该路径被放弃；连接的最后一个句柄被释放；对于路径 0，对端地址
  变化而控制器没有 `reset_path()`，此时连接会换上一个新的控制器。在迁移、NAT 重绑定或路径变化之后应重新获取
  引用，而不是继续保留。
- `write_all()` 和 `read_some()` 借用缓冲区，直到任务完成。`connect_early` 在调用返回前复制请求。
  `io::injected::send` 回调在其任务完成前借用载荷。
- 连接和监听器复制自己的 `tls::config` 和 `transport_options`；这些副本共享选项中的 `token_cache`。

## 限制与默认值

| 设置 | 值 |
|:--|:--|
| 握手超时（`transport_options::handshake_timeout`） | 10 秒；为空时握手没有单独的限制 |
| 空闲超时（`transport_options::idle_timeout`） | 30 秒；为空时本端不设空闲超时 |
| 保活（`transport_options::keep_alive`） | 关闭；设置时至多每半个空闲超时发送一次 |
| 路径验证（`add_path`、`rebind`、`migrate`、`hop_ports`） | 三次探测超时 |
| 版本 | `{version::v1, version::v2}` |
| 初始 ALPN 列表 | `{"pace-quic"}` |
| ALPN 标识符 / 编码后的列表 | 1–255 字节 / 最多 65535 字节 |
| TLS 版本 | 仅 1.3 |
| 客户端信任 | 默认使用系统信任库 |
| IPv6 监听器 | 仅 IPv6 |
| 带作用域的 IPv6 目标地址 | 保留 |
| DATAGRAM 帧大小 / 队列 | 65,527 字节 / 每个方向默认 128 条、8 MiB |
| 多路径初始路径 ID 上限 | 最多 8 |
| 每个 `token_cache` 的地址验证令牌 | 64 个 |
| NEW_TOKEN 令牌有效期 / 使用次数 / 监听器记住的已用令牌 | 2 小时 / 1 次 / 65,536 个 |
| Retry 令牌有效期 | 30 秒 |
| 连接 ID 长度（`cid::random`） | 12 字节 |
| 向对端签发的连接 ID | 对端的 `active_connection_id_limit`，最多 4 个；每个被退役的都会补发 |
| 监听器为其保留状态的关闭中连接 | 4,096 个，各保留三个探测超时；之后改用无状态重置 |
| UDP 发送失败后的重试 | 1 ms，逐次加倍至 128 ms |
| 连接关闭前同一帧的丢失次数 | 16 次，且历时至少一个空闲超时（至少 30 秒） |
| 探测超时退避 | 每次加倍，最多一分钟（探测超时本身更长时为一个探测超时） |
| 对端持续发送但不确认时，连接关闭前的探测超时次数 | 10 次之后对端发来了包（因退避至少约 1000 个探测超时），且至少一个空闲超时（至少 30 秒）内没有新的确认 |
| 初始流数量上限（`initial_max_streams_bidi`、`_uni`） | 64 和 64 |
| 通告的 `min_ack_delay` / `max_ack_delay` | 1 ms / 25 ms |
| 监听器组的工作线程 | 1 至 256 个；其连接 ID 为策略的 ID 加一个八位组 |
| 监听器组中为一个工作线程排队的数据报 | 4,096 个 |
| 单套接字监听器组中一个中继工作线程尚未结算的转交数据包 | 1,024 个 |
| 监听器组各工作线程核对的来自客户端的无状态重置 | 每秒 1,024 次 |

每流和每连接的流控窗口初值分别是 256 KiB 和 4 MiB，最大可增至 1 MiB 和 16 MiB（`transport_options::initial_max_stream_data`、
`initial_max_data`、`max_stream_data_window`、`max_data_window`）。相邻的未读流分片合并到大小有限的块中，
以限制内存分配和排队开销。监听器最多可排队 256 个待接受连接。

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
