# 20. Connect peers and a browser

[中文](20-peers.zh.md) · [Learning path](README.md) · [Gateway on a named site](19-gateway.md)

Choose [P2P](../reference/p2p/README.md) for two C++ programs that need a UDP path or a TCP stream.
Choose [WebRTC](../reference/webrtc/README.md) to exchange messages with a browser. Signaling is the
application's way of telling the peers how to reach and authenticate each other. It can close once the
channel is ready. Arrange new signaling if you need to restart ICE later.

## Get a UDP path

The excerpts use `<pace/pace.hpp>` and `using namespace pace;`. For this part alone, enable `--p2p=y`.
Bind the socket to an active interface. Provide an `exchange` callback that sends the local description
over an authenticated, private connection and returns the peer's description with only authorized targets.
Use `controlling` at one end and `controlled` at the other.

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

With no STUN servers, `gather` returns a host candidate. For NAT traversal supply authorized STUN endpoints,
or [reserve a TURN backup](../reference/p2p/README.md#turnudp). Start `run()` on the returned session.
A C++ application can now send plain datagrams. For direct TCP, exchange credentials and the listener's
reachable address instead, then call `accept_tcp` on the listener and `dial_tcp` on the other peer.

## Choose delivery guarantees

For a browser enable `--webrtc=y`. A position update can lose its value before a retransmission arrives.
Allow later updates to overtake it. For a file, omit the options and keep reliable, ordered delivery.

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

The browser sees `ordered === false` and `maxRetransmits === 0`. The send completes when queued.
If receiving the last update matters, choose reliable delivery and add an application acknowledgement.

## Nest the tasks

For WebRTC the two descriptions come from an authenticated SDP offer and answer. Use the same ICE
credentials as the nominated path and the local identity that produced the advertised fingerprint.
Pass the fresh session to `publish` before starting its pump. The outer group keeps ICE alive for DTLS.
The inner group joins SCTP before the borrowed DTLS connection goes away, including on failure.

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

## Run both offer directions

The [complete example](../../examples/webrtc/README.md) generates an identity and arranges one-time,
local WebSocket signaling. It opens reliable channels in both directions and checks a file after a stream
reset. Run the following in the PACE checkout.

```sh
xmake f -c -m release --webrtc=y --websocket=y --examples=y --http1=n --tls=n --tests=n -y
xmake build webrtc_signaling
python3 -m http.server 8000 --bind 127.0.0.1 --directory examples/webrtc
```

In a second terminal, replace the address with your active IPv4 interface.

```sh
xmake run webrtc_signaling 192.168.1.20 8000
```

Open the printed single-use URL on this computer and select **Browser offers**. Look for
`DTLS verified role=active`, `DCEP opened` and `DataChannel passed`. Start the binary again and open the
new URL. Choose **PACE offers**. Expect `role=passive` and a second successful transfer.
Stop the page server with Ctrl-C. To automate all six delivery modes use the example's `--profiles` test.
