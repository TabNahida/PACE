<!-- source-hash: 09dfb1c75ed4 -->
# HTTP/3

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::http3` 是 HTTP/3（RFC 9114）客户端和服务端，运行在协商了 ALPN `h3` 的已认证 [QUIC](../quic/README.zh.md)
连接之上。默认由 PACE 实现分帧和 QPACK（RFC 9204）。请求和响应使用 [`<pace/http.hpp>`](../http/README.zh.md) 中与协议无关的
`http::request` 和 `http::response`。一次性客户端返回缓冲好的正文。已连接的客户端和服务端路由都能流式处理正文。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http3.hpp>` | `http3 = true`（同时启用 QUIC） |

QUIC 模块支持的后端均可使用。设置 `http3_backend = "nghttp3"` 可选择 nghttp3 1.18.0。Windows 上选择
`quic_backend = "native"`。构建定义 `PACE_HAS_HTTP3`。启用 `dns = true` 后 URL 客户端会解析主机名，否则 URL 中必须是数字地址。对应的 C++ 命名模块
是 `pace.http3`。

本模块有批量客户端（`async_exchange`、`async_get`），在你已建立的 QUIC 连接上发送请求；以及 URL 客户端（`fetch`、
`get`、`post` 及其 `async_` 形式），每次调用打开一条连接。

## 概要

```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello over HTTP/3, " + request.target + "!");
}

int main()
{
    pace::quic::context server_config(pace::quic::role::server);
    server_config.use_certificate_chain("localhost.pem", "localhost-key.pem");
    server_config.set_alpn_protocols({"h3"});
    pace::quic::context client_config;
    client_config.load_verify_file("ca.pem");
    client_config.set_alpn_protocols({"h3"});

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(pace::http3::serve(listener, hello));

                    auto connection =
                        co_await pace::quic::connect(client_config, listener.local_endpoint(), "localhost");
                    std::vector<pace::http::request> requests(2);
                    requests[0].method = "GET";
                    requests[0].target = "/one";
                    requests[1].method = "GET";
                    requests[1].target = "/two";
                    auto responses =
                        co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(requests));
                    for (const auto& response : responses) // In request order.
                    {
                        std::cout << response.status << ' ' << response.body << '\n';
                    }

                    listener.close(); // serve() joins its connections and returns.
                    co_await server;
                }
            );
        }
    );
}
```

## 类型

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_header_fields = 100;
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    std::size_t max_concurrent_streams = 32;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_concurrent_handlers = 32;
    std::optional<std::size_t> max_streamed_body_bytes{};
};
```

每条连接的上限，客户端和服务端对收发的消息都适用。每个函数的最后一个参数都是 `limits`。

- `max_header_bytes`：每个流解码后的头部字节数（名称与值的长度之和，每个字段另加 32 字节）。初始头部和 trailers
  共用这一额度。
- `max_header_fields`：每个流的头部字段数。
- `max_body_bytes`：每个流每个方向缓冲的消息体。0 只允许空消息体。
- `max_streamed_body_bytes`：流式路由上每个方向的可选总字节上限。默认未设置。QUIC 流控限制传输中尚未消费的数据量。
  服务端将已到达的请求数据合并成最多 16 KiB 的块，再交给流式 handler。
- `max_concurrent_streams`：同时打开的请求流数，也是客户端批量请求的最大数量；对端允许的数量可能更少，此时客户端
  随额度到达再打开更多的流。
- `max_requests_per_connection`：一条连接整个生命周期内的请求数。
- `max_concurrent_handlers`：一条连接上同时运行的服务端 handler 任务数；实际上限为
  `min(max_concurrent_handlers, max_concurrent_streams)`。设为 1 时 handler 串行执行。

`max_header_bytes`、`max_header_fields` 和 `max_requests_per_connection` 必须大于零；`max_concurrent_streams` 和
`max_concurrent_handlers` 必须在 1–10,000 之间。

### HTTP/3 上的消息字段

共用消息类型到 HTTP/3 的映射与 [HTTP/2](../http2/README.zh.md#类型) 相同：收到的消息 version 为 `"HTTP/3"`，
`authority` 和 `target` 提供 `:authority` 和 `:path`，生成的帧信息取代 `Content-Length` 和 `Host`，连接专用
字段会被拒绝，支持 trailers，HEAD 以及 204、205、304 不带消息体。CONNECT 隧道使用流式路由和 `connection::open_tunnel()`。

服务端在分派请求前用 `; ` 拼接 Cookie 字段。QPACK 接收时保留 `header_field::never_index`，发送时遵循该标记。

### `connection` 与 `request_stream`

用已建立的 QUIC 连接、请求的 authority 和可选限额构造 `http3::connection`。独立的
`request(request)` 调用可在连接所属的 context 上并发运行。QUIC 确认释放流槽位后，驱动会立即检查排队的请求。
传入 `request_stream` 后，
`upload` 和 `receive` 回调可同时运行。上传回调返回空字符串表示输入结束。接收回调获得响应头和
`body_reader`，调用结果包含响应元数据和尾字段。上传长度已知时设置 `content_length`。

```cpp
pace::http3::connection client(std::move(transport), "localhost");
const auto reply = co_await client.request({.method = "GET", .target = "/health"});
co_await client.close_gracefully();
```

发送 CONNECT 请求时，用 `open_tunnel()` 取得 `http::tunnel`。扩展 CONNECT 需要设置
`request.connect_protocol` 和路径，客户端会等待对端声明支持该扩展（RFC 9220）。服务端的流式
CONNECT handler 用 `co_await writer.accept_tunnel()` 接受请求。扩展 CONNECT 没有匹配的 handler 时返回 501。
隧道可独立读、写和关闭写端。
在隧道打开期间保留客户端连接。参见 [HTTP/3 上的 WebSocket](../websocket/README.zh.md#http3)。

## 函数

### 批量客户端

```cpp
task<std::vector<http::response>> async_exchange(quic::connection transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

在各自独立的双向流上发送整批请求，并按请求顺序返回响应。调用接管 `transport`（一条已建立且协商出 ALPN `h3` 的
连接），并在这批请求结束后关闭它。驱动协程同时处理读、写和流额度。一批必须包含 1 到 `max_concurrent_streams`
个请求，并且不超过 `max_requests_per_connection`。任何一个流被拒绝、重置、截断或格式错误，整个调用都会失败：
没有部分结果，也不会重试。

```cpp
task<http::response> async_get(quic::connection transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

只含一个 `GET target` 的批量请求。其他方法、自定义头部或多个请求请使用 `async_exchange`。

### 服务端

```cpp
task<void> serve_connection(quic::connection transport, http::handler handle, limits bounds = {});
```

服务一条已建立且协商出 `h3` 的连接，直到对端结束或连接失败。错误和取消会传播。

```cpp
task<void> serve(quic::listener& listener, http::handler handle, limits bounds = {});
```

在 `listener` 上接受连接并逐一服务，直到监听器被关闭或调用被取消；随后取消并等待所有已接受的连接结束，再正常
返回。监听器的服务端 context 需要证书和 ALPN `{"h3"}`。失败的握手或连接只结束它自己；引擎失败会传播。

### 一次请求后的应用裸流

双方约定完成一次 HTTP/3 请求后切换协议时，客户端使用 `exchange_for_handoff`，服务端使用
`serve_for_handoff`。客户端得到 HTTP 响应和可选的 `handed_off_connection`。服务端在对端确认响应后取得交接对象。
只有 2xx 响应允许交接。其他状态（含不安全早期请求的 425）会结束交换。

在后续应用交换期间保留交接对象，它持有已经接收的 HTTP/3 流和原 QUIC 连接。收到响应后，客户端使用
`handoff->transport.open_stream()`，服务端接受新的双向流。应用负责该流的帧格式，以及切换后才到达的对端单向流。

### URL 客户端

```cpp
task<http::response> async_fetch(io_context&, std::string url, http::request, limits bounds = {});
task<http::response> async_get(io_context& io, std::string url, limits bounds = {});
task<http::response> async_post(io_context& io, std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
task<http::response> async_fetch(std::string url, http::request request, limits bounds = {});
task<http::response> async_get(std::string url, limits bounds = {});
task<http::response> async_post(std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
http::response fetch(std::string url, http::request request, blocking_options wait = {}, limits bounds = {});
http::response get(std::string url, blocking_options wait = {}, limits bounds = {});
http::response post(std::string url, std::string body, std::string content_type = "application/octet-stream",
                    blocking_options wait = {}, limits bounds = {});

// The caller's QUIC client configuration.
task<http::response> async_fetch(io_context&, const quic::context&, std::string url, http::request,
                                 limits bounds = {});
task<http::response> async_get(io_context& io, const quic::context& trust, std::string url, limits bounds = {});
http::response fetch(const quic::context& trust, std::string url, http::request request,
                     blocking_options wait = {}, limits bounds = {});
http::response get(const quic::context& trust, std::string url, blocking_options wait = {}, limits bounds = {});

// A native TLS configuration (native_tls = true); ALPN is set to {"h3"} and the configuration is copied.
task<http::response> async_fetch(io_context&, const tls::config& settings, std::string url, http::request,
                                 limits bounds = {});
task<http::response> async_get(io_context& io, const tls::config& settings, std::string url, limits bounds = {});
http::response fetch(const tls::config& settings, std::string url, http::request request,
                     blocking_options wait = {}, limits bounds = {});
http::response get(const tls::config& settings, std::string url, blocking_options wait = {}, limits bounds = {});
```

每次调用通过首条成功建立的 QUIC 连接发送一个请求并返回其响应。只接受 `https://` URL。不提供 `quic::context` 时使用系统
信任库和 ALPN `h3`；调用方提供的 context 必须自行设置 ALPN `{"h3"}`，并比调用活得更久。传入 `tls::config` 时使用原生引擎的信任库、证书固定、
验证回调、ECH、票据和密钥日志，其 ALPN 会被替换为 `h3`。服务端把 ALPN 为 `{"h3"}` 的 `tls::config` 传给
`quic::listen`，照常服务该监听器即可。主机名 URL 交错尝试 IPv6 和 IPv4 的 QUIC 握手，待连接时按 250 ms 间隔发起下一次尝试。这些调用与其他 URL 客户端共用 URL、请求和截止时间规则，见 [URL 客户端](../http/clients.zh.md)。阻塞形式在
私有 context 上运行，在 PACE context 内调用会抛出 `std::logic_error`。

### 在统一客户端中使用 HTTP/3

使用 [`http::client`](../http/clients.zh.md#http3-发现与回退) 可通过 Alt-Svc 或 HTTPS 记录发现 HTTP/3。
连接池选择最先就绪的连接，因此 QUIC 需要获得足够的流额度，才能开启控制流和 QPACK 流。
原生 QUIC TLS 后端支持相同配置时继承 TCP 的信任策略，否则连接池使用 TCP，除非调用方设置了
`http3_tls` 或 `quic_config`。所有可用 DNS 绑定都提供 ECH 时，需要支持 ECH 的路径。
连接池以原始 HTTPS 主机验证替代服务，在 QUIC 失败或收到 HTTP 421 后可通过 TCP 重试符合条件的请求。
[DNS over HTTPS](../dns/README.zh.md#dns-over-https) 也可复用 HTTP/3 连接，并限制等待初始流额度的时间。


## 错误

| 情况 | 异常 |
|:--|:--|
| 无效的 `limits`、连接未协商 ALPN `h3`、空 authority、批量为空或过大、无效请求或发出的头部、`CONNECT`、非 `https` URL | `std::invalid_argument` |
| 头部或消息体超出上限 | 受影响的客户端请求抛出 `std::length_error` |
| 对端通过 `H3_REQUEST_REJECTED` 或 GOAWAY 拒绝了尚未处理的请求 | `http::request_refused`，派生自 `http::protocol_error` |
| 对端协议错误、格式错误的消息、流被重置或不完整、对端打开过多的流 | `http::protocol_error` |
| 取消，或 context 已停止 | `std::system_error`，`std::errc::operation_canceled` |
| QUIC 失败 | 同 [QUIC](../quic/README.zh.md#错误) 所列 |

处理器在发送响应头前失败时，该流得到 `500 Internal Server Error` 响应。`serve()` 隔离各个已接受的连接；
`serve_connection()` 和 `async_exchange()` 会传播错误。

## 线程与并发

- 所有调用都在拥有 QUIC 连接的 context 上运行。每条连接由一个驱动协程独占 HTTP/3 引擎和 QUIC 流，它等待 QUIC 事件，
  从不使用固定时长的休眠。
- 在一条连接内，已完整接收的请求并发运行各自的 handler，最多 `min(max_concurrent_handlers, max_concurrent_streams)`
  个。handler 的结果进入有界队列并显式唤醒驱动协程。等待异步 I/O 的 handler 不会阻塞协议推进或其他流；handler 中
  的同步工作会阻塞 context。共享的 handler 状态必须能容忍协程交错执行。
- 响应可能乱序完成；批量结果保持请求顺序。

## 生命周期与所有权

- `async_exchange`、`async_get`、`serve_connection` 和 URL 客户端接管各自的连接，并在完成前关闭它。
- `serve()` 借用 `listener`，它必须比调用活得更久。关闭监听器会在 `serve()` 返回前取消并等待所有已接受的连接。
- 每条连接打开自己的控制流以及 QPACK 编码器流和解码器流。响应正文块保持存活，直到 QUIC 接收。nghttp3 后端将正文块保留到 QUIC 确认为止。
- 连接结束时，排队中的请求被丢弃，正在运行的 handler 被取消，并在调用返回前等待它们结束。handler 内的 PACE 等待
  会自动观察到这一取消；自定义 awaiter 必须参与[取消](../runtime/structured-concurrency.zh.md)。

## 限制与默认值

| 设置 | 默认值 | 范围 |
|:--|--:|:--|
| `max_header_bytes` | 每流 16 KiB，头部与尾字段合计 | 1 字节–16 MiB |
| `max_header_fields` | 每流 100 | 非零 |
| `max_body_bytes` | 每流每方向 1 MiB | 0 = 只允许空消息体 |
| `max_concurrent_streams` | 32 | 1–10,000 |
| `max_requests_per_connection` | 1,000 | 非零 |
| `max_concurrent_handlers` | 32 | 1–10,000 |
| `max_buffered_body_bytes` | 每条连接接收正文共 32 MiB | 0 = 只允许空的缓冲正文 |
| `max_qpack_table_bytes` | 每个方向 4 KiB | 0–1 MiB |
| `max_qpack_blocked_streams` | 16 | 受并发流上限约束 |
| `max_qpack_blocked_bytes` | 每条连接 256 KiB | 0 = 不暂存字段段 |
| `max_control_bytes` | 64 KiB | 256 字节–16 MiB |
| `max_peer_resets_per_second` | 100 | 对端诱发的重置与拒绝 |
| URL 客户端信任 | 系统信任库，ALPN `h3` | |

原生引擎收发 QPACK 动态表指令。达到本地阻塞字节预算时，引擎仅用 `H3_EXCESSIVE_LOAD` 重置受影响的流。
超过通告的阻塞流数上限属于连接错误。nghttp3 的编码器会计入尚未交给 QUIC 的排队插入，因此该后端在两个方向
都使用静态 QPACK。nghttp3 将单个字段解码到自己的缓冲区后，PACE 在逐字段回调中检查字段大小上限。

两种引擎都按 Priority 字段和 PRIORITY_UPDATE（RFC 9218）调度响应，每发送 64 KiB 就给等待中的低优先级流一次机会。已结束流的优先级更新会被忽略。

服务端达到请求数上限时发送 GOAWAY，处理完已接受的流并确保响应 FIN 送达。客户端收到 GOAWAY 后停止打开新流，
并取消服务端拒绝的流。`connection::close_gracefully()` 等待本地请求完成，再发送客户端 GOAWAY。
`http::client` 可在另一条连接上重试一次被对端重置拒绝的缓冲请求。GOAWAY 拒绝已提交的流时会报告
`http::request_refused`，显式连接和一次性调用也会报告这项错误。对于批量请求，该结果只描述其中一个流，
能否重试应逐个请求判断。共用路由器按 authority 和 QUIC SNI 选择虚拟主机，两者指向不同主机时返回 421。

[流式路由](../http/router.zh.md)的请求读取和响应写出都受流量控制约束。客户端收到对端的
`STOP_SENDING(H3_NO_ERROR)` 时停止上传，并继续读取响应直到 FIN。其他情况下，一次性客户端即使先收到
响应，也会等待上传完成。QUIC 后端支持时，流式服务端处理器提前拒绝请求会通知客户端停止上传。

请求流重置会取消其处理器，已缓冲的正文仍计入预算，直到处理器退出。处理器在发送响应头前失败时会在该流上返回
500，发送响应头后失败时会以 `H3_INTERNAL_ERROR` 重置该流。取消使用 `H3_REQUEST_CANCELLED`。
CONNECT 成功后由 DATA 帧承载隧道数据，后续 HEADERS 帧属于协议错误。
使用 [`http::client`](../http/clients.zh.md) 可在多次调用之间复用连接并进行多路复用。

服务端接受 MAX_PUSH_ID。暂不支持服务器推送和 WebTransport。

## 参见

- 传输层 [QUIC](../quic/README.zh.md)
- [HTTP 消息与 handler](../http/README.zh.md)、[路由](../http/router.zh.md)、[URL 客户端](../http/clients.zh.md)
- [HTTP/2](../http2/README.zh.md)、[协议调优](../../guides/protocol-tuning.zh.md)
- 教程：[QUIC 与 HTTP/3](../../tutorial/13-quic-and-http3.zh.md)
- [可运行示例](../../../examples/tutorial_http3.cpp)
- [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114)、[RFC 9204](https://www.rfc-editor.org/rfc/rfc9204)、
  [nghttp3 programmer's guide](https://nghttp2.org/nghttp3/programmers-guide.html)

## 代理连接

在 URL 客户端的 limits 中设置 `.proxy = &chain`，可通过 SOCKS5 UDP ASSOCIATE 或 CONNECT-UDP 承载 QUIC 数据包。
隧道两个方向的 UDP 载荷上限都须达到 1200 字节。[代理选项](../proxy/README.zh.md)

`connection::open_datagrams(request)` 打开承载 RFC 9297 HTTP 数据报的扩展 CONNECT。
在流式处理器中用 `body_writer::accept_datagrams()` 接受隧道。在 QUIC 传输支持 DATAGRAM 时，
两套 HTTP/3 引擎都与对端协商 `SETTINGS_H3_DATAGRAM`。将 `limits::enable_datagrams` 设为 `false`
可使用 Capsule。双方都可以在请求流上接收 DATAGRAM Capsule。`max_payload_size()` 已扣除 QUIC DATAGRAM 中
四分之一流 ID 的长度。CONNECT 响应成功后才开始解析 Capsule。如果扩展要求通告 `Capsule-Protocol`，
该字段必须是有效的结构化字段布尔真值。解析器忽略格式正确的参数，并分段跳过未知类型的 Capsule。Capsule 格式有误时，
`datagram_tunnel::receive()` 抛出 `http::protocol_error`，并用 `H3_MESSAGE_ERROR` 重置受影响的流。
收到属于在用请求的数据报，而该请求没有定义数据报语义时，用 `H3_DATAGRAM_ERROR` 重置该流。
GOAWAY 会关闭在用的数据报隧道，此时本端发出的重置不计入对端重置预算。见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。
