# 16. An edge gateway

[中文](16-edge-gateway.zh.md) · [Learning path](README.md) · [Previous: SOCKS5](15-socks5.md)

This gateway serves two virtual hosts behind HAProxy. It forwards API and WebSocket traffic and runs a
separate loopback CONNECT listener for one approved destination.

## Build the gateway

Save this as `xmake.lua` in a new project.

```lua
add_rules("mode.debug", "mode.release")
set_languages("cxx20")
add_requires("pace", {configs = {proxy = true, http1 = true}})

target("edge")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

Save this as `main.cpp`. PACE's listener trusts PROXY headers from the local HAProxy socket.
The forward-proxy handler checks the target before it connects.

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

This program assembles the edge from the parts under `http::app`: routers, a TCP listener that trusts PROXY headers
and `http1::serve`, the HTTP/1 server, which also answers the forward proxy's HTTP/1.1 `CONNECT` requests. For
virtual hosts and reverse proxies alone, the sites of an `http::app` do the same with less code
([multi-protocol server](../guides/multi-protocol-server.md)).

Build and run `xmake` and `xmake run edge`. Run an HTTP origin with
`python3 -m http.server 9000 --bind 127.0.0.1`. For the WebSocket origin, run PACE's WebSocket example
with `xmake run -P . tutorial_websocket serve 9092` from its configured source checkout.

## Send traffic through HAProxy

Run HAProxy with the file below using `haproxy -f haproxy.cfg`.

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

Both commands reach the HTTP origin. The gateway selects the API host from `Host` and stores the address
HAProxy supplied in `request.connection->peer`. Use `request.connection->proxy_header` to read V2 TLVs.

Connect a WebSocket client to `ws://127.0.0.1:8000/socket` with the authority
`chat.events.example.test:8000`. The wildcard selects the events router, which forwards the Upgrade to
the echo server. A 101 lets the relay carry WebSocket frames in both directions. An HTTPS listener can serve
the same routers. Register its certificates by SNI, and use an HTTP/2 listener or ALPN dispatch to support
WebSockets over HTTP/2. [TLS reference](../reference/tls/README.md#server-name-routing-sni) · [HTTP/2 reference](../reference/http2/README.md)

## Set tunnel limits

Set `gateway::reverse_proxy_options::tunnel_idle_timeout` to the longest quiet period for an upgraded connection. For a
WebSocket client that sends a ping every 45 seconds, a two-minute inactivity limit leaves room for missed
pings; the default closes a tunnel after five quiet minutes. `max_tunnels` bounds open tunnels per upstream and
worker (32 by default), and `tunnel_timeout` adds a total lifetime limit if you need one. A tunnel to an HTTP/1
upstream also keeps its `max_connections` slot while it is open. The request deadline covers the handshake. [Gateway options](../reference/gateway/README.md)

## Forward PROXY metadata to an upstream

Set `gateway::reverse_proxy_options::upstream_proxy_protocol` to `proxy_protocol::version::v2` when the upstream
expects a PROXY header. The gateway sends the header before TLS or HTTP and carries TLVs from the trusted
incoming connection. Use V1 for a peer that only accepts textual headers.
[Gateway reference](../reference/gateway/README.md) · [TCP listener reference](../reference/net/tcp.md#proxy-protocol)

## Stream requests to HTTP/2 or HTTP/3

Select the upstream protocol with its URL. This route forwards request and response chunks as they arrive.
It carries gRPC response trailers back to an HTTP/2 client.

<!-- snippet: tutorial-edge-h2-upstream -->
```cpp
http::router api;
api.mount("/rpc", gateway::reverse_proxy("/rpc", {"h2://127.0.0.1:9443"}));
```

Enable `http2 = true` and `tls = true` in the PACE package. Use `h2c://` for prior-knowledge HTTP/2 over
TCP. To use an `h3://` upstream, enable `http3 = true`. For local certificates signed by a private CA,
load its PEM file into a `tls::config` with `tls::load_verify_file` and pass that configuration as
`gateway::reverse_proxy_options::upstream_tls`.

Set `reverse_proxy_options::timeout` for the upstream setup through the final response head. For an established
RPC, set `stream_idle_timeout` to the longest expected gap between messages in either direction (60 seconds by
default; an empty optional disables it). Set `stream_timeout` when the exchange needs a total limit after the head;
it is off by default.

## Serve SOCKS5 and HTTP on one port

Enable `proxy = true` and include `<pace/gateway.hpp>`. Keep the bound listener from the earlier example and
replace its serving task with this call inside the task group.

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

Pass a configured TLS server context in `gateway::gateway_options::tls` to offer HTTPS and HTTP/2 with ALPN.
For HTTP/3 ingress, give the same router to `http3::serve()` on a UDP listener. The shared TCP listener's
`accept_timeout` also bounds the first HTTP request head. After it, `gateway_options::http1` and
`gateway_options::http2` apply their own finite defaults: an HTTP/1 connection waits at most 60 seconds
(`header_timeout`) for each request head, an idle HTTP/2 connection is closed after 60 seconds (`idle_timeout`), and
each request must arrive within 5 minutes (`request_timeout`).

## Route encrypted ClientHello traffic

Set `gateway_options::ech` to the frontend's ECH keys and backend entries. Give each inner name or wildcard
the TCP endpoint of its TLS backend. A backend handling inner ClientHello messages uses
`tls::config::ech_backend = true` and accepts traffic only from the frontend. Add a route for the public name
to a backend with its certificate and current retry configs. When that listener expects an incoming PROXY
header, set the version on its backend entry. The backend must begin its handshake within `accept_timeout`. [Gateway reference](../reference/gateway/README.md#split-mode-ech)

Next: [17. WebTransport](17-webtransport.md)
