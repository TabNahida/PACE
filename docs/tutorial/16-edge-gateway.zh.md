<!-- source-hash: cc728dd25161 -->
# 搭建边缘网关

[English](16-edge-gateway.md) · [教程](README.zh.md)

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

```cpp
#include <pace/pace.hpp>

using namespace pace;

task<void> connect_local(http::request request, http::body_reader&, http::body_writer& writer)
{
    proxy::access_request access{
        request.connection->peer.value(), {}, proxy::command::connect, {"127.0.0.1", 9000}
    };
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
    run([](io_context& io) -> task<void>
    {
        http::router api, events, edge, forward;
        api.mount("/", http::reverse_proxy("/", {"http://127.0.0.1:9000"}));
        events.mount("/socket", http::reverse_proxy("/socket", {"http://127.0.0.1:9092"}));
        edge.host("api.example.test", std::move(api));
        edge.host("*.events.example.test", std::move(events));
        edge.get("/", [] { return http::text("No virtual host matched\n", 404); });
        forward.add("CONNECT", "/", connect_local);

        tcp::listener gateway(io, {"127.0.0.1", 8080},
            {.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1/32"}}});
        tcp::listener connect_proxy(io, {"127.0.0.1", 8081});
        co_await with_task_group([&](task_group& group) -> task<void>
        {
            (void)group.spawn(http::serve(gateway, edge));
            (void)group.spawn(http::serve(connect_proxy, forward));
            co_await group.join();
        });
    });
}
```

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

用 `http::proxy_options::tunnel_idle_timeout` 设置升级后的连接可连续空闲多久。如果 WebSocket 客户端每 45 秒发一次
ping，可把空闲上限设为 2 分钟，给偶尔丢失的 ping 留出余量。用 `max_tunnels` 限制每个上游、每个 worker 的隧道数，
需要限制隧道总时长时可用 `tunnel_timeout`。请求的截止时间覆盖升级握手。[网关选项](../reference/gateway/README.zh.md)

## 向上游传递 PROXY 信息

上游需要 PROXY 头部时，把 `http::proxy_options::upstream_proxy_protocol` 设为
`proxy_protocol::version::v2`。网关在 TLS 或 HTTP 字节之前发送头部，并保留来自可信连接的 TLV。
只接受文本头部的上游可使用 V1。
[网关参考](../reference/gateway/README.zh.md) · [TCP 监听器参考](../reference/net/tcp.zh.md)
