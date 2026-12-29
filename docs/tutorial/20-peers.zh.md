<!-- source-hash: 710edac743a2 -->
# 20. 点对点连接与浏览器通信

[English](20-peers.md) · [学习路径](README.zh.md) · [在具名站点运行网关](19-gateway.zh.md)

两个 C++ 程序只需要 UDP 路径或 TCP 流时可以选用 [P2P](../reference/p2p/README.zh.md)。
需要与浏览器交换消息时选用 [WebRTC](../reference/webrtc/README.zh.md)。
信令由应用提供，用来告诉双方如何连接和认证对方。通道就绪后可以关闭信令。以后要重启 ICE 时需要再次交换信令。

## 建立 UDP 路径

以下片段使用 `<pace/pace.hpp>` 和 `using namespace pace;`。单独使用本节功能只需启用 `--p2p=y`。
把套接字绑定到活动接口。传入 `exchange` 回调，通过保密且经过身份认证的连接发送本地描述，
返回只含经授权目标的对端描述。一端使用 `controlling`，另一端使用 `controlled`。

<!-- snippet: tutorial-peers-connect -->
```cpp
using exchange_peers = std::function<task<p2p::description>(const p2p::description&)>;

task<p2p::udp_session> direct(udp::socket socket, p2p::ice_role role, exchange_peers exchange)
{
    auto local = co_await p2p::gather(socket);
    auto peer = co_await exchange(local);
    co_return co_await p2p::open_udp(std::move(socket), std::move(local), std::move(peer), role);
}
```

不传 STUN 服务器时，`gather` 返回 host 候选。穿越 NAT 时可提供经授权的 STUN 端点，
或[预留 TURN 中继](../reference/p2p/README.zh.md#turnudp)。启动返回会话的 `run()` 后，
C++ 应用就能发送明文数据报。使用 TCP 直连时，交换凭据和监听器的可达地址，再由一端在监听器上调用
`accept_tcp`，另一端调用 `dial_tcp`。

## 选择传递保证

浏览器互通需启用 `--webrtc=y`。位置更新等到重传时可能已经过时，可以让后续更新越过它。
传输文件时省略选项，使用默认的可靠有序模式。

<!-- snippet: tutorial-peers-channel -->
```cpp
task<void> send_position(webrtc::sctp_association& association)
{
    webrtc::data_channel_options delivery{.ordered = false, .max_retransmits = 0};
    auto channel = co_await association.open("position", "xy", delivery);
    co_await channel.send_text("18,42");
    co_await channel.close();
}
```

浏览器端看到 `ordered === false` 和 `maxRetransmits === 0`。发送完成表示消息已经入队。
如果最后一次更新也必须送达，应选择可靠模式并增加应用层应答。

## 按依赖关系嵌套任务组

WebRTC 使用的两份描述来自经过认证的 SDP offer 和 answer。ICE 凭据必须与提名的路径一致，
本地身份也必须与公布的指纹一致。将新会话传给 `publish`，让它启动驱动任务。
外层任务组在 DTLS 运行期间维持 ICE，内层任务组确保 SCTP 在借用的 DTLS 连接销毁前退出，失败时也一样。

<!-- snippet: tutorial-peers-pumps -->
```cpp
task<void> publish(
    p2p::udp_session& ice,
    std::shared_ptr<const crypto::credentials> identity,
    webrtc::data_description local,
    webrtc::data_description peer
)
{
    co_await with_task_group(
        [&](task_group& paths) -> task<void>
        {
            auto checks = paths.spawn(ice.run());
            auto dtls = co_await webrtc::open_dtls(ice, identity, local, peer);
            webrtc::sctp_association association(dtls, local, peer);
            co_await with_task_group(
                [&](task_group& data) -> task<void>
                {
                    auto pump = data.spawn(association.run());
                    co_await send_position(association);
                    association.stop();
                    co_await std::move(pump);
                }
            );
            co_await dtls.close();
            co_await ice.shutdown();
            co_await std::move(checks);
        }
    );
}
```

## 分别让两端发起

[完整示例](../../examples/webrtc/README.zh.md)会生成身份并建立一次性本机 WebSocket 信令。
两端各自打开可靠通道，重置流后还会校验一份文件。在 PACE 源码目录执行以下命令。

```sh
xmake f -c -m release --webrtc=y --websocket=y --examples=y --http1=n --tls=n --tests=n -y
xmake build webrtc_signaling
python3 -m http.server 8000 --bind 127.0.0.1 --directory examples/webrtc
```

在第二个终端执行以下命令，把示例地址换成活动接口的 IPv4 地址。

```sh
xmake run webrtc_signaling 192.168.1.20 8000
```

在本机打开程序打印的一次性网址，选择 **Browser offers**。观察 `DTLS verified role=active`、
`DCEP opened` 和 `DataChannel passed`。重新启动程序，用新网址选择 **PACE offers**。
这一次应看到 `role=passive`，并再次成功传输。按 Ctrl-C 停止页面服务器。
需要自动检查全部六种传输模式时，使用示例提供的 `--profiles` 测试。
