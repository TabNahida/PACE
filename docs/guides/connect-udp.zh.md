<!-- source-hash: 68ce0d44cffc -->
# 用 CONNECT-UDP 代理 UDP

[English](connect-udp.md) · [指南](README.zh.md)

在 PACE 包配置中启用 `proxy = true`。使用 `masque://` 跳点时启用 `http3 = true`；如果
`https://` 跳点通过 ALPN 协商 HTTP/2，则启用 `tls = true` 和 `http2 = true`。
HTTP/1.1 代理使用 Upgrade 和 Capsule 协议，客户端以绝对形式发送代理 URI。用 PACE 提供 HTTP/1.1 服务时，
启用 `http1 = true`。

```lua
add_requires("pace", {configs = {proxy = true, http3 = true}})
add_packages("pace")
```

## 向目标发送数据报

建立关联时传入目标。CONNECT-UDP 关联在整个生命周期内都绑定到该目标。

```cpp
pace::proxy::chain route({"masque://proxy.example:443"});
const pace::proxy::address target{"192.0.2.53", 53};
auto udp = co_await route.associate(target);
co_await udp.send_to(pace::as_bytes(query), target);
auto reply = co_await udp.receive_from();
```

在关联所属的 `io_context` 上调用这些方法。`max_payload_size()` 返回 UDP 发送载荷上限，该值可随 QUIC 路径变化。
HTTP/3 在双方都启用时使用 QUIC DATAGRAM，否则使用 Capsule。`uses_quic_datagrams()` 返回是否使用 QUIC DATAGRAM。
发送队列满时可以丢弃数据报。

默认请求路径为 `/.well-known/masque/udp/{target_host}/{target_port}/`。可通过 `route.connect_udp_path`
配置不同的路径和查询串，使用 RFC 6570 的两个简单变量。例如，`/relay/{target_host,target_port}` 可展开为
`/relay/192.0.2.53,53`。PACE 会对 IPv6 地址中的冒号进行百分号编码，并接受带前导零的端口号。
代理 URL 中的用户信息用于 Basic 代理认证。HTTPS 与 MASQUE 默认使用系统信任验证代理证书。
可分别用 `route.trust` 和 `route.quic_trust` 指定应用的信任配置。MASQUE 使用 ALPN 为 `h3` 的
`tls::config`。两种借用的配置都必须在代理链使用期间保持有效。用 `route.quic_transport` 调整外层 MASQUE 连接。

如需经代理查询 DNS，把 `dns::options::servers` 设为明确的数字地址，并设置
`dns::options::upstream = proxy::udp_dns_transport(route)`。访问 HTTP/3 源站时，在 HTTP/3 URL 选项中传入
`.proxy = &route`，并独立配置源站的 QUIC 信任。内层 QUIC 开始握手前，隧道两个方向的 UDP 载荷上限都须达到 1200 字节。

## 提供 UDP 代理服务

将处理器挂载到模板的固定路径前缀。同一处理器可用于 HTTP/1.1、HTTP/2 和 HTTP/3 服务端。

```cpp
pace::proxy::connect_udp_options options;
options.authorize = [](const pace::proxy::access_request& request)
{
    return pace::proxy::access_decision{
        .allow = request.target.host == "192.0.2.53" && request.target.port == 53
    };
};
pace::http::router routes;
routes.mount("/.well-known/masque/udp", pace::proxy::connect_udp(std::move(options)));
```

`authorize` 可以检查请求目标、客户端地址（可用时）和用户。数字目标地址在检查前会被规范化。
`authenticate` 可以验证请求凭据并提供用户名。代理用 `authorize_endpoint` 检查候选数字地址。
未设置该回调时，代理会再次调用 `authorize`。

处理器为每个会话绑定一个 UDP 套接字，默认同时接纳 256 个会话。会话空闲两分钟后关闭，即使客户端的请求方向
还开着，也会释放 HTTP 流。处理器的副本共享会话上限。详见[代理参考](../reference/proxy/README.zh.md)。
