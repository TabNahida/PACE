<!-- source-hash: 0dd593f03da6 -->
# 16. 搭建边缘网关

[English](16-edge-gateway.md) · [学习路线](README.zh.md) · [上一章：SOCKS5](15-socks5.zh.md)

这个网关部署在 HAProxy 后面，为两个虚拟主机转发 API 和 WebSocket 流量，并另设一个回环 CONNECT 监听器，
只允许连接一个指定目标。

## 构建网关

在新项目中把以下内容保存为 `xmake.lua`。

```lua
add_rules("mode.debug", "mode.release")
set_languages("cxx20")
add_requires("pace", {configs = {proxy = true, http1 = true}})

target("edge")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

将以下内容保存为 `main.cpp`。PACE 监听器信任本机 HAProxy 套接字送来的 PROXY 头部。
正向代理处理器先检查目标，再建立连接。

<!-- program: examples/tutorials/16_edge.cpp -->
```cpp
#include <pace/pace.hpp>

using namespace pace;

task<void> connect_local(http::request request, http::body_reader&, http::body_writer& writer)
{
    proxy::access_request access{request.connection->peer.value(), {}, proxy::command::connect, {"127.0.0.1", 9000}};
    if (access.source.address != "127.0.0.1" || request.target != "127.0.0.1:9000")
    {
        co_await writer.start(http::text("", 403), 0);
        co_return;
    }

    auto origin = co_await tcp::connect(tcp::endpoint{access.target.host, access.target.port});
    auto tunnel = co_await writer.accept_tunnel();
    (void)co_await relay(tunnel, origin, {.idle_timeout = std::chrono::seconds(30)});
}

int main()
{
    run(
        [](io_context& io) -> task<void>
        {
            http::router api, events, edge, forward;
            api.mount("/", gateway::reverse_proxy("/", {"http://127.0.0.1:9000"}));
            events.mount("/socket", gateway::reverse_proxy("/socket", {"http://127.0.0.1:9092"}));
            edge.host("api.example.test", std::move(api));
            edge.host("*.events.example.test", std::move(events));
            edge.get("/", [] { return http::text("No virtual host matched\n", 404); });
            forward.add("CONNECT", "/", connect_local);

            tcp::listener gateway(
                io,
                {"127.0.0.1", 8080},
                {.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1/32"}}}
            );
            tcp::listener connect_proxy(io, {"127.0.0.1", 8081});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(gateway, edge));
                    (void)group.spawn(http1::serve(connect_proxy, forward));
                    co_await group.join();
                }
            );
        }
    );
}
```

这个程序用 `http::app` 底下的组件搭建边缘网关：路由器、信任 PROXY 头的 TCP 监听器，以及 HTTP/1 服务器
`http1::serve`，它也负责应答正向代理收到的 HTTP/1.1 `CONNECT` 请求。如果只需要虚拟主机和反向代理，用 `http::app`
的站点能以更少的代码做到同样的事（见[多协议服务器](../guides/multi-protocol-server.zh.md)）。

用 `xmake` 构建，再用 `xmake run edge` 启动。用 `python3 -m http.server 9000 --bind 127.0.0.1`
启动 HTTP 源站。WebSocket 源站可以使用 PACE 的示例，在已配置的源码目录运行
`xmake run -P . tutorial_websocket serve 9092`。

## 通过 HAProxy 访问

将下列配置保存为 `haproxy.cfg`，然后运行 `haproxy -f haproxy.cfg`。

```text
defaults
    mode tcp
    timeout connect 3s
    timeout client 30s
    timeout server 30s

frontend public
    bind 127.0.0.1:8000
    default_backend pace

backend pace
    server edge 127.0.0.1:8080 send-proxy-v2
```

```sh
curl --noproxy '*' --resolve api.example.test:8000:127.0.0.1 http://api.example.test:8000/
curl --noproxy '' --proxytunnel --proxy http://127.0.0.1:8081 http://127.0.0.1:9000/
```

两个命令都访问同一个 HTTP 源站。网关按 `Host` 选中 API 主机，并在 `request.connection->peer` 中提供
HAProxy 报告的地址。V2 TLV 可从 `request.connection->proxy_header` 读取。

用 WebSocket 客户端连接 `ws://127.0.0.1:8000/socket`，将 authority 设为 `chat.events.example.test:8000`。
通配模式选中 events 路由表，代理把 Upgrade 请求发给回显服务。收到 101 后，隧道双向传输 WebSocket 帧。
HTTPS 监听器也可使用同一路由表。按 SNI 注册证书，并使用 HTTP/2 监听器或按 ALPN 分派，即可支持 HTTP/2 上的
WebSocket。[TLS 参考](../reference/tls/README.zh.md) · [HTTP/2 参考](../reference/http2/README.zh.md)

## 设置隧道限制

用 `gateway::reverse_proxy_options::tunnel_idle_timeout` 设置升级后的连接可连续空闲多久。如果 WebSocket 客户端每 45 秒发一次
ping，可把空闲上限设为 2 分钟，给偶尔丢失的 ping 留出余量；默认在 5 分钟没有流量后关闭隧道。`max_tunnels`
限制每个上游、每个 worker 的隧道数（默认 32），需要限制隧道总时长时可用 `tunnel_timeout`。通往 HTTP/1 上游的隧道在打开期间
还占用一个 `max_connections` 名额。请求的截止时间覆盖升级握手。[网关选项](../reference/gateway/README.zh.md)

## 向上游传递 PROXY 信息

上游需要 PROXY 头部时，把 `gateway::reverse_proxy_options::upstream_proxy_protocol` 设为
`proxy_protocol::version::v2`。网关在 TLS 或 HTTP 字节之前发送头部，并保留来自可信连接的 TLV。
只接受文本头部的上游可使用 V1。
[网关参考](../reference/gateway/README.zh.md) · [TCP 监听器参考](../reference/net/tcp.zh.md)

## 向 HTTP/2 或 HTTP/3 上游流式转发

用上游 URL 选择协议。下面的路由一边接收正文块，一边向另一端转发，并向 HTTP/2 客户端返回 gRPC 响应的
trailer 字段。

<!-- snippet: tutorial-edge-h2-upstream -->
```cpp
http::router api;
api.mount("/rpc", gateway::reverse_proxy("/rpc", {"h2://127.0.0.1:9443"}));
```

在 PACE 包中启用 `http2 = true` 和 `tls = true`。使用 TCP 上的先验知识 HTTP/2 时，改用 `h2c://`。
要连接 `h3://` 上游，启用 `http3 = true`。若本地证书由私有 CA 签发，
用 `tls::load_verify_file` 把 PEM 文件加载进一个 `tls::config`，再把它设为
`gateway::reverse_proxy_options::upstream_tls`。

用 `reverse_proxy_options::timeout` 限制从上游建连到收到最终响应头的阶段。RPC 建立后，用
`stream_idle_timeout` 约束双向消息之间允许的最长间隔（默认 60 秒；设为空的 optional 即关闭）。若要限制响应头之后的总时长，
可设置 `stream_timeout`，它默认关闭。

## 在一个端口提供 SOCKS5 和 HTTP

启用 `proxy = true` 并包含 `<pace/gateway.hpp>`。保留前一示例中已绑定的监听器，在任务组内将服务调用换成
下面的代码。

<!-- snippet: tutorial-edge-socks -->
```cpp
proxy::server_options socks;
socks.authorize = [](const proxy::access_request& request)
{
    return proxy::access_decision{
        .allow = request.cmd == proxy::command::connect && request.target.host == "127.0.0.1"
    };
};
(void)group.spawn(gateway::serve_gateway(gateway, edge, {}, socks));
```

通过 `gateway::gateway_options::tls` 传入 TLS 服务端 context，可用 ALPN 提供 HTTPS 和 HTTP/2。
要接收 HTTP/3，把共用的路由器交给 UDP 监听器上的 `http3::serve()`。共用 TCP 监听器的
`accept_timeout` 也约束首个 HTTP 请求头。之后由 `gateway_options::http1` 和 `gateway_options::http2`
各自的有限默认值接管：HTTP/1 连接等待每个请求头最多 60 秒（`header_timeout`），空闲的 HTTP/2 连接在 60 秒后
关闭（`idle_timeout`），每个请求都必须在 5 分钟内到达（`request_timeout`）。

## 路由加密的 ClientHello

通过 `gateway_options::ech` 设置 ECH 前端密钥和后端条目，为每个内层名称或通配模式指定 TLS 后端的 TCP 地址。
处理内层 ClientHello 的后端设置 `tls::config::ech_backend = true` 且仅接受前端流量。为公开名称设置路由，
指向提供相应证书和当前重试配置的后端。如果该监听器需要 PROXY 头部，可在对应后端条目设置版本。
后端必须在 `accept_timeout` 内开始应答握手。
[网关参考](../reference/gateway/README.zh.md)

下一章：[17. WebTransport](17-webtransport.zh.md)
