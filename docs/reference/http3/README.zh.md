<!-- source-hash: 3d6566a19cf7 -->
# HTTP/3

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::http3` 是 HTTP/3（RFC 9114）客户端和服务端，运行在协商了 ALPN `h3` 的已认证 [QUIC](../quic/README.zh.md)
连接之上。PACE 实现分帧和 QPACK（RFC 9204）。请求和响应使用 [`<pace/http.hpp>`](../http/README.zh.md) 中与协议无关的
`http::request` 和 `http::response`。一次性客户端返回缓冲好的正文。已连接的客户端和服务端路由都能流式处理正文。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http3.hpp>`（内容在 `<pace/http3/protocol.hpp>`） | `http3 = true`（同时启用 QUIC） |

构建定义 `PACE_HAS_HTTP3`。启用 `dns = true` 后，URL 客户端会解析主机名，否则 URL 中必须使用数字地址。
对应的 C++ 命名模块是 `pace.http3`。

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
    pace::tls::config server_config;
    server_config.identity = pace::crypto::credentials::from_pem_files("localhost.pem", "localhost-key.pem");
    server_config.alpn = {"h3"};
    pace::tls::config client_config;
    client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("ca.pem");
    client_config.alpn = {"h3"};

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
                    co_await std::move(server);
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
    std::optional<std::size_t> max_streamed_body_bytes{};
    std::size_t max_buffered_body_bytes = std::size_t{32} * 1024 * 1024;
    std::size_t max_concurrent_streams = 32;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_concurrent_handlers = 32;
    std::size_t max_informational_responses = 8;
    std::size_t max_dynamic_table_bytes = 4096;
    std::size_t max_qpack_blocked_streams = 16;
    std::size_t max_qpack_blocked_bytes = std::size_t{256} * 1024;
    std::size_t max_resets_per_window = 100;
    std::chrono::milliseconds abuse_window{1000};
    std::size_t max_control_bytes = std::size_t{64} * 1024;
};
```

每条连接上客户端和服务端接收内容的上限。客户端调用直接接受 `limits`，服务端通过 `server_options::bounds` 接受。
对端超出上限时，其所在的流或连接以 `http::protocol_error` 失败。[限制与默认值](#限制与默认值)列出了所有字段。

- `max_header_bytes`：每个流收到的解码后头部字节数（名称与值的长度之和，每个字段另加 32 字节）。请求头或最终
  响应头、信息性头部和 trailers 共用这一额度。
- `max_header_fields`：每个流收到的头部字段数，计数方式相同。
- `max_body_bytes`：每个流接收的缓冲正文字节数。0 只允许空消息体。发出的正文不受它限制。
- `max_streamed_body_bytes`：每个流式正文可选的接收总字节上限。默认未设置。QUIC 流控限制传输中尚未消费的数据量。
  服务端将已到达的请求数据合并成最多 16 KiB 的块，再交给流式 handler。
- `max_concurrent_streams` 限制每条连接上同时处理的请求流数，也决定客户端批量请求的最大数量。对端允许的数量可能更少，
  此时客户端随额度到达再打开更多的流。服务端额外容纳最多 10 条请求流，用于等待完整头部或等待 QUIC 确认响应；
  超出这一额度的请求收到 `H3_REQUEST_REJECTED`。控制流和 QPACK 流等对端单向流由 QUIC 按独立额度接纳。
- `max_requests_per_connection`：一条连接整个生命周期内的请求数。
- `max_concurrent_handlers`：一条连接上同时运行的服务端 handler 任务数；实际上限为
  `min(max_concurrent_handlers, max_concurrent_streams)`。设为 1 时 handler 串行执行。

`max_header_bytes`、`max_header_fields` 和 `max_requests_per_connection` 必须大于零，`max_concurrent_streams` 和
`max_concurrent_handlers` 必须在 1–10,000 之间，`abuse_window` 必须大于零；否则接收这些上限的调用抛出
`std::invalid_argument`。

### `client_options` 与 `server_options`

```cpp
struct client_options
{
    const quic::transport_options* transport = nullptr;
    const proxy::chain* proxy = nullptr;
    const tls::config* tls = nullptr;
};

struct server_options
{
    limits bounds{};
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(60);
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    bool webtransport = false;
    http::handler_error_callback on_error{};
};
```

`client_options` 是每个 URL 调用的最后一个参数。`tls` 借用 `https://` 源站的 TLS 配置，默认使用系统信任库。调用将配置复制一份，在副本上设置 ALPN `h3`。
请保持原配置存活且不变直到调用完成。也可以沿用带 `configuration` 参数的重载。同时指定两者或为 `http://` 设置
`tls` 会抛出 `std::invalid_argument`。已建立连接的接口不接收 `client_options`。

`transport` 设置源站连接的 QUIC 选项，为空时使用
`quic::transport_options{}`。`proxy` 让连接经由代理链建立，为空时直接连接。两者都是借用的，必须比调用活得更久。
构建未包含代理模块时，设置 `proxy` 会抛出 `std::errc::not_supported` 的 `std::system_error`。

`serve`、`serve_connection`、`serve_for_handoff` 和 `serve_until_handoff` 的最后一个参数都是 `server_options`：

- `bounds`：每条连接的接收上限。
- `idle_timeout`：连接持续这么久没有打开的请求流后，发送 GOAWAY 平稳关闭。监听器的 QUIC 空闲超时仍然适用。
- `request_timeout`：流打开这么久后请求仍未完整到达时，重置该请求流。CONNECT 请求收到请求头即算完整。
  流式处理器的 `body_reader` 随后以 `http::protocol_error` 失败。
- `send_timeout`：因对端不读取而使响应毫无进展的最长时间，默认 60 秒。有响应数据待发、却在这么久内得不到流量控制额度的请求流，
  会以 `H3_REQUEST_CANCELLED` 重置；其他流继续工作，不再有流的连接由 `idle_timeout` 结束。等待连接级额度的流本身不算停滞，
  因为各流轮流共用它：只有整个连接在这么久内没有写出任何数据时，这样的流才会被重置。它衡量的是没有进展的时间，而不是响应的持续时间。
  检查它的定时器以超时的四分之一为间隔，只在有流等待额度时运行，因此空闲的打开流没有任何开销，到期最多大约晚四分之一个超时被发现。
  不再确认或完全不发送任何数据的对端由 QUIC 丢包检测和 QUIC 空闲超时关闭。
- `webtransport`：提供 [WebTransport](../webtransport/README.zh.md)（`SETTINGS_WT_ENABLED`），并把 WebTransport 流交给它们的
  会话；`CONNECT` 路由上的 `webtransport::accept_handler` 接受会话。默认关闭，需要 `webtransport` 模块。

超时为空表示不限制。设置的超时必须大于零，否则调用抛出 `std::invalid_argument`。

服务端达到 `max_requests_per_connection` 时会发送
[GOAWAY](https://www.rfc-editor.org/rfc/rfc9114.html#section-5.2)，携带第一个被拒绝的流 ID。
已接受的响应可以正常完成。排空后服务端会等待一个平滑往返时间（限制在 5–25 毫秒），
让对端从连接池中移除这条连接。期间新到的请求会收到 `H3_REQUEST_REJECTED`，无法延长等待。
监听器停机或收到对端 GOAWAY 时会提前结束等待。等待协议切换时，移交接口另有规则。

### HTTP/3 上的消息字段

共用消息类型到 HTTP/3 的映射与 [HTTP/2](../http2/README.zh.md#类型) 相同：收到的消息 version 为 `"HTTP/3"`，
`authority` 和 `target` 提供 `:authority` 和 `:path`，生成的帧信息取代 `Content-Length` 和 `Host`，连接专用
字段会被拒绝，支持 trailers，HEAD 以及 204、205、304 不带消息体。Content-Type 和 Date 规则也相同：
服务端发送 `response.content_type`，响应的 `headers` 中若有 Content-Type 字段则以第一个取代它；除非 `headers` 中已有
`date`，还会添加 `date` 字段。与 HTTP/2 不同，
请求的部分内容以 QUIC 0-RTT 数据到达时，服务端会设置 `request.early_data`，并对不安全的方法返回 425。CONNECT 隧道使用流式路由和 `connection::open_tunnel()`。

服务端在分派请求前用 `; ` 拼接 Cookie 字段。QPACK 接收时保留 `header_field::never_index`，发送时遵循该标记。

### `connection` 与 `request_stream`

用已建立且协商出 ALPN `h3` 的 QUIC 连接、请求的 authority 和可选限额构造 `http3::connection`。连接参数的类型是
`http3::transport_connection`，即 `quic::connection_base` 的别名，`quic::connection` 可转换为该类型。连接只能在
空闲时移动。独立的 `request(request)` 调用可在连接所属的 context 上并发运行。超出 `max_requests_per_connection`
的请求抛出 `std::logic_error`。QUIC 确认释放流槽位后，驱动会立即检查排队的请求。
传入 [`http::request_stream`](../http2/README.zh.md#connection-和-request_stream)（HTTP/2 也使用该类型）后，
`upload` 和 `receive` 回调可同时运行。上传回调返回空字符串表示输入结束。接收回调获得响应头和
`body_reader`，调用结果包含响应元数据和尾字段。上传长度已知时设置 `content_length`；上传在达到该长度前结束时抛出 `std::invalid_argument`。

可设置 `request_stream::trailers` 回调，在上传结束后返回要发送的尾字段。
用 `request_stream::informational` 在最终响应头之前按顺序接收信息性响应头。缓冲式交换也可以单独设置这个回调。
服务端流式处理器可用 `body_writer::inform()` 发送最多八个信息性响应头。`max_body_bytes` 只限制接收的正文，
不限制客户端上传。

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
task<std::vector<http::response>> async_exchange(transport_connection transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

在各自独立的双向流上发送整批请求，并按请求顺序返回响应。调用接管 `transport`（一条已建立且协商出 ALPN `h3` 的
连接），并在这批请求结束后关闭它。驱动协程同时处理读、写和流额度。一批必须包含 1 到 `max_concurrent_streams`
个请求，并且不超过 `max_requests_per_connection`。任何一个流被拒绝、重置、截断或格式错误，整个调用都会失败：
没有部分结果，也不会重试。

```cpp
task<http::response> async_get(transport_connection transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

只含一个 `GET target` 的批量请求。其他方法、自定义头部或多个请求请使用 `async_exchange`。

### 服务端

```cpp
task<void> serve_connection(transport_connection transport, http::handler handle, server_options options = {});
```

服务一条已建立且协商出 `h3` 的连接；其他 ALPN 会抛出 `std::invalid_argument`。handler 抛出的异常在其所在流上变为
500 响应。对端结束连接时，或空闲超过 `idle_timeout` 的连接在 GOAWAY 后关闭时，调用返回。传输错误、对端协议错误和
取消会传播。

```cpp
task<void> serve(transport_listener& listener, http::handler handle, server_options options = {});
```

`transport_listener` 是 `quic::listener_base` 的别名。

在 `listener` 上接受连接并逐一服务，直到监听器被关闭或调用被取消；随后取消并等待所有已接受的连接结束，再正常
返回。监听器的服务端 context 需要证书和 ALPN `{"h3"}`。失败的握手或连接只结束它自己；引擎失败会传播。调用自身的
期限到期时，同样取消并等待所有连接结束，然后抛出 `std::errc::timed_out`。

即使流没有收到新数据，接收驱动也会检查重置和停止发送请求。QUIC 有缓冲数据、收到 FIN 或报告错误时，驱动才尝试读取该流，并且仅解析 QUIC 实际返回的字节。仅当至少有一个字段段被 QPACK 阻塞时，才逐流检查阻塞状态。完整的 HEADERS 帧直接从接收缓冲区解码；
遇到分片或需要等待 QPACK 动态表插入时，驱动会保留相应字节。
服务端解码 QPACK 时将普通请求字段写入传给处理函数的头字段表，伪字段单独解码。接收缓冲区释放后，
请求仍持有这些字段。服务端复用有限数量的流表节点，仅在流的两个方向都结束后检查最终确认。
对于只含协议自动生成字段的缓冲响应，每条服务端连接可复用一个已编码的响应头，条件是状态码、Content-Length
较短的 Content-Type 以及 Date 所在的秒均相同。QUIC 按可用的流额度和包空间一起接收帧头与正文，并在接收最后一个字节时附上 FIN。
[HTTP/3 服务端测量](../../performance/protocols.zh.md#http3-服务端吞吐量)

### 一次请求后的应用裸流

```cpp
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport, std::string authority, http::request outgoing, limits bounds = {});
task<std::optional<handed_off_connection>> serve_for_handoff(transport_connection transport, http::handler handle,
                                                             server_options options = {});
task<std::optional<handed_off_connection>> serve_until_handoff(transport_connection transport, http::handler handle,
                                                               server_options options = {});
```

双方约定完成一次 HTTP/3 请求后切换协议时，客户端使用 `exchange_for_handoff`（接受 `limits`），服务端使用
`serve_for_handoff`（接受 `server_options`）。客户端得到 HTTP 响应和可选的 `handed_off_connection`。服务端在对端确认响应后取得交接对象。
只有 2xx 响应允许交接。其他状态（含不安全早期请求的 425）会结束交换。

在后续应用交换期间保留交接对象，它持有已经接收的 HTTP/3 流和原 QUIC 连接。收到响应后，客户端使用
`handoff->transport().open_stream()`，服务端接受新的双向流。应用负责该流的帧格式，以及切换后才到达的对端单向流。
销毁交接对象时，HTTP/3 的控制流和 QPACK 流保持打开而不被重置，因为其中任何一个结束时对端都会关闭连接
（`H3_CLOSED_CRITICAL_STREAM`）；之后在这些流上到达的数据会被丢弃。

服务端只在切换响应得到确认后才切换。如果对端先重置或停止了该请求流，或者 `send_timeout` 重置了它，服务端关闭连接并返回
`std::nullopt`；服务端等待期间虽然不再读取其他内容，仍会观察对端的重置和 STOP_SENDING。

QUIC DATAGRAM 在切换前后都归应用所有。交接接口省略 `SETTINGS_H3_DATAGRAM`，避免对端的 HTTP/3 层读取应用的数据报。对端在响应之后立即发送、
而调用仍在等待确认或等待其流结束时到达的 DATAGRAM，会留在连接的队列中，供 `handoff->transport().receive_datagram()` 读取。

`serve_until_handoff` 服务同时面向浏览器和应用协议客户端的连接，适用于通过 HTTP/3 认证、并伪装成普通网站的协议（如
Hysteria 2）。它的服务方式与 `serve_connection` 相同：任意数量的并发请求、流式处理器和 CONNECT 隧道，以及通常的超时。
缓冲处理器返回设置了 `http::response::handoff` 的 2xx 响应即可切换连接；未标记的 2xx 响应以及标记了但状态不是 2xx 的响应
都是普通响应。被标记的响应得到确认后，调用返回该连接：

```cpp
auto handoff = co_await pace::http3::serve_until_handoff(
    std::move(connection),
    [](pace::http::request request) -> pace::task<pace::http::response>
    {
        if (request.method == "POST" && request.target == "/auth" && authenticated(request))
        {
            co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
        }
        co_return co_await masquerade(std::move(request)); // 普通网站
    });
if (handoff)
{
    // 在 handoff->transport() 上使用应用流和 DATAGRAM。
}
```

切换时服务端停止从连接读取。客户端之后打开的请求流留在连接的队列中，交给应用。与 `serve_for_handoff` 一样，服务端从一开始就将
QUIC DATAGRAM 留给应用。切换前的数据报隧道在请求流上使用 DATAGRAM Capsule。
切换在包含被标记响应的那一批处理器结果处理完之后生效：同一批中完成的响应都是普通响应。此时仍在
进行的请求连同其处理器一起取消，其流以 `H3_REQUEST_CANCELLED` 重置，头部尚未到达的请求流也一样；已经完整的响应会在调用
返回之前送达。调用还会等待被取消的处理器返回，因此忽略取消的处理器会推迟调用返回。不发送
GOAWAY：HTTP/3 控制流和 QPACK 流随 `handed_off_connection` 保持打开。请求数上限照常生效，但接受了
`max_requests_per_connection` 个请求之后，排空连接的 GOAWAY 要等到不再有可能切换的缓冲请求在处理中才决定；只有没有请求
切换时才像 `serve_connection` 那样发送。在此之前，之后的请求以 `H3_REQUEST_REJECTED` 拒绝。
连接在没有切换的情况下结束时（对端关闭，或空闲超过 `idle_timeout` 后先发 GOAWAY 再关闭），调用返回 `std::nullopt`。错误和取消的传播方式与 `serve_connection` 相同。不提供
WebTransport：设置 `options.webtransport` 会抛出 `std::invalid_argument`。切换之后，客户端发起的双向流只属于应用；之后
HTTP/3 请求和应用流不再共用该连接（没有像 quic-go 的流劫持器那样按首个帧类型认领流的钩子）。

#### 借用带类型的连接

```cpp
template <class Policies>
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    quic::basic_connection<Policies>& transport, std::string authority, http::request outgoing, limits bounds = {});
template <class Policies>
task<std::optional<handed_off_connection>> serve_for_handoff(quic::basic_connection<Policies>& transport,
                                                             http::handler handle, server_options options = {});
template <class Policies>
task<std::optional<handed_off_connection>> serve_until_handoff(quic::basic_connection<Policies>& transport,
                                                               http::handler handle, server_options options = {});
template <class Policies>
task<void> serve_connection(quic::basic_connection<Policies>& transport, http::handler handle,
                            server_options options = {});
```

以左值传入 `quic::basic_connection<Policies>` 时，调用借用该连接而不是把它移入调用，调用者因此保留连接的类型：交换进行期间
可以用 `inject()` 喂入 `io::injected` 端口上的连接（握手和响应都经此到达），之后还能访问 `congestion()`，例如根据 HTTP 交换
协商出的带宽选择控制器。此时返回的 `handed_off_connection` 引用调用者的连接（`&handoff->transport() == &connection`），
只持有 HTTP/3 流。连接必须比调用和 `handed_off_connection` 都活得更久，期间不得移动：`handoff->transport()` 引用该连接，
连接移动后即成为悬空引用。`handed_off_connection` 可以先于连接销毁，连接仍可使用（它持有的 HTTP/3 流保持打开）。其余行为
与拥有连接的版本相同；交换失败时仍会关闭连接。

### URL 客户端

```cpp
task<http::response> async_fetch(io_context& io, std::string url, http::request outgoing, limits bounds = {},
                                 client_options options = {});
task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(io_context& io, std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {},
                                client_options options = {});
task<http::response> async_fetch(std::string url, http::request outgoing, limits bounds = {},
                                 client_options options = {});
task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {},
                                client_options options = {});
[[nodiscard]] http::response fetch(std::string url, http::request outgoing, blocking_options wait = {},
                                   limits bounds = {}, client_options options = {});
[[nodiscard]] http::response get(std::string url, blocking_options wait = {}, limits bounds = {},
                                 client_options options = {});
[[nodiscard]] http::response post(std::string url, std::string body,
                                  std::string content_type = "application/octet-stream", blocking_options wait = {},
                                  limits bounds = {}, client_options options = {});

// The client copies the TLS configuration and sets ALPN to {"h3"}.
task<http::response> async_fetch(io_context& io, const tls::config& configuration, std::string url,
                                 http::request outgoing, limits bounds = {}, client_options options = {});
task<http::response> async_get(io_context& io, const tls::config& configuration, std::string url,
                               limits bounds = {}, client_options options = {});
[[nodiscard]] http::response fetch(const tls::config& configuration, std::string url, http::request outgoing,
                                   blocking_options wait = {}, limits bounds = {}, client_options options = {});
[[nodiscard]] http::response get(const tls::config& configuration, std::string url, blocking_options wait = {},
                                 limits bounds = {}, client_options options = {});
```

每次调用通过首条成功建立的 QUIC 连接发送一个请求并返回响应。只接受 `https://` URL。默认使用系统信任库，ALPN 为
`h3`。调用者可通过 `tls::config` 设置验证策略、ECH、票据、客户端凭据和密钥日志，调用仍使用 ALPN `h3`。
服务端向 `quic::listen` 传入 ALPN 为 `{"h3"}` 的 TLS 配置，并可设置 `client_auth = pace::tls::client_authentication::require`
启用双向 TLS。
[客户端证书](../tls/README.zh.md#客户端证书)

通过 `client_options::transport` 配置源站 QUIC 版本等传输参数。调用完成前，这些借用的选项必须保持有效。
多次调用可复用选项，共享地址验证令牌缓存。`configuration` 必须比调用活得更久，`io` 必须比返回的 task 活得更久。启用 DNS 后，直连域名时会在 IPv6 和 IPv4 地址之间竞速 QUIC 握手。若上一次尝试仍在进行且有其他可用地址，250 毫秒后发起下一次尝试。数字地址跳过 DNS。
[URL 客户端](../http/clients.zh.md)说明了 URL、请求和截止时间的通用规则。阻塞形式使用私有 context，在 PACE
context 中调用时会抛出 `std::logic_error`。

### 在统一客户端中使用 HTTP/3

使用 [`http::client`](../http/clients.zh.md#http3-发现与回退) 可通过 Alt-Svc 或 HTTPS 记录发现 HTTP/3。
连接池选择最先就绪的连接，因此 QUIC 需要获得足够的流额度，才能开启控制流和 QPACK 流。
QUIC 的 TLS 能应用相同配置时继承 TCP 的信任策略，否则连接池使用 TCP，除非调用方设置了
`http3_tls`。所有可用 DNS 绑定都提供 ECH 时，需要支持 ECH 的路径。
连接池以原始 HTTPS 主机验证替代服务，在 QUIC 失败或收到 HTTP 421 后可通过 TCP 重试符合条件的请求。
通过 `pool_options::http3_transport` 设置连接池访问源站时的 QUIC 传输选项。
[DNS over HTTPS](../dns/README.zh.md#dns-over-https) 也可复用 HTTP/3 连接，并限制等待初始流额度的时间。


## 错误

可通过 `server_options::on_error` 注册[处理函数异常回调](../http/README.zh.md)。下文描述默认行为。

| 情况 | 异常 |
|:--|:--|
| 无效的 `limits` 或 `server_options`、连接未协商 ALPN `h3`、空 authority、批量为空或过大、无效请求或发出的头部、批量中的 `CONNECT`、非 `https` URL | `std::invalid_argument` |
| 发出的头部超出 `max_header_bytes` 或 `max_header_fields`、上传短于其 `content_length` | `std::invalid_argument` |
| 对端通过 `H3_REQUEST_REJECTED` 或 GOAWAY 拒绝了尚未处理的请求 | `http::request_refused`，派生自 `http::protocol_error` |
| 对端协议错误、格式错误的消息、流被重置或不完整、对端打开过多的流 | `http::protocol_error` |
| 收到的数据超出上限 | `http::protocol_error`，`std::errc::message_size` |
| 在 `connection` 上超出 `max_requests_per_connection` 的请求 | `std::logic_error` |
| 取消，或 context 已停止 | `std::system_error`，`std::errc::operation_canceled` |
| QUIC 失败 | 同 [QUIC](../quic/README.zh.md#错误) 所列 |

`http::protocol_error` 派生自 `std::system_error`。其错误码等于 `std::errc::protocol_error`，对端超出上限时等于
`std::errc::message_size`。应先于 `std::system_error` 捕获它。

处理器在发送响应头前失败时，该流得到 `500 Internal Server Error` 响应。`serve()` 隔离各个已接受的连接；
`serve_connection()` 和 `async_exchange()` 会传播错误。

## 线程与并发

- 所有调用都在拥有 QUIC 连接的 context 上运行。每条连接由一个驱动协程独占 HTTP/3 引擎和 QUIC 流，它等待 QUIC 事件，
  从不使用固定时长的休眠。
- 在一条连接内，已完整接收的请求并发运行各自的 handler，最多 `min(max_concurrent_handlers, max_concurrent_streams)`
  个。handler 的结果进入有界队列并显式唤醒驱动协程。等待异步 I/O 的 handler 不会阻塞协议推进或其他流；handler 中
  的同步工作会阻塞 context。共享的 handler 状态必须能容忍协程交错执行。
- 服务端在本轮调度中启动缓冲模式的处理器。如果处理器立即完成，响应可以在同一轮进入 QUIC 发送队列。
  处理器挂起后会继续占用并发名额，直到它退出。
- 响应可能乱序完成；批量结果保持请求顺序。

## 生命周期与所有权

- `async_exchange`、`async_get`、`serve_connection` 和 URL 客户端接管各自的连接，并在完成前关闭它：CONNECTION_CLOSE
  写入套接字后才返回；套接字无法接收时，最多逗留 100 ms。因此即使调用之后 context 立即停止，关闭包也会发出。经 `masque://`
  代理时，URL 客户端还会在同样的逗留时间内优雅关闭到代理的 HTTP/3 连接。
- `serve()` 借用 `listener`，它必须比调用活得更久。关闭监听器会在 `serve()` 返回前取消并等待所有已接受的连接。
- 每条连接打开自己的控制流以及 QPACK 编码器流和解码器流。响应正文块保持存活，直到 QUIC 接收。
- 连接结束时，排队中的请求被丢弃，正在运行的 handler 被取消，并在调用返回前等待它们结束。handler 内的 PACE 等待
  会自动观察到这一取消；自定义 awaiter 必须参与[取消](../runtime/structured-concurrency.zh.md)。

## 限制与默认值

| 设置 | 默认值 | 范围 |
|:--|--:|:--|
| `max_header_bytes` | 每流 16 KiB，头部与尾字段合计 | 1 字节–16 MiB |
| `max_header_fields` | 每流 100 | 非零 |
| `max_body_bytes` | 每流接收 1 MiB | 0 = 只允许空消息体 |
| `max_streamed_body_bytes` | 未设置 | 每个流式正文的接收总量 |
| `max_buffered_body_bytes` | 每条连接接收正文共 32 MiB | 0 = 只允许空的缓冲正文 |
| `max_concurrent_streams` | 32 | 1–10,000 |
| `max_requests_per_connection` | 1,000 | 非零 |
| `max_concurrent_handlers` | 32 | 1–10,000 |
| `max_informational_responses` | 8 | 每个请求的信息性响应头数量 |
| `max_dynamic_table_bytes` | 每个方向 4 KiB | 0–1 MiB；0 禁用 QPACK 动态压缩 |
| `max_qpack_blocked_streams` | 16 | 受并发流上限约束 |
| `max_qpack_blocked_bytes` | 每条连接 256 KiB | 0 = 不暂存字段段 |
| `max_resets_per_window` | 100 | 每个 `abuse_window` 内对端诱发的流重置与拒绝 |
| `abuse_window` | 1 秒 | 大于零 |
| `max_control_bytes` | 64 KiB | 256 字节–16 MiB |
| URL 客户端信任 | 系统信任库，ALPN `h3` | |

PACE 收发 QPACK 动态表指令。达到本地阻塞字节预算时，引擎仅用 `H3_EXCESSIVE_LOAD` 重置受影响的流。
超过通告的阻塞流数上限属于连接错误。

两种引擎都按 Priority 字段和 PRIORITY_UPDATE（RFC 9218）调度响应，每发送 64 KiB 就给等待中的低优先级流一次机会。已结束流的优先级更新会被忽略。

服务端达到请求数上限时发送 GOAWAY，处理完已接受的流并确保响应 FIN 送达。客户端收到 GOAWAY 后停止打开新流，
并取消服务端拒绝的流。`connection::close_gracefully()` 等待本地请求完成，再发送客户端 GOAWAY 并关闭连接；
CONNECTION_CLOSE 写入套接字后才完成。如果它先被取消，例如期限短于到对端的往返时间，它会立即关闭连接，
并在取消向上传播前最多再等待 100 毫秒，让该数据包写入套接字。
`http::client` 可在另一条连接上重试一次被对端重置拒绝的缓冲请求。GOAWAY 拒绝已提交的流时会报告
`http::request_refused`，显式连接和一次性调用也会报告这项错误。对于批量请求，该结果只描述其中一个流，
能否重试应逐个请求判断。共用路由器按 authority 和 QUIC SNI 选择虚拟主机，两者指向不同主机时返回 421。

[流式路由](../http/router.zh.md)的请求读取和响应写出都受流量控制约束。客户端收到对端的
`STOP_SENDING(H3_NO_ERROR)` 时停止上传，并继续读取响应直到 FIN。其他情况下，一次性客户端即使先收到
响应，也会等待上传完成。流式服务端处理器提前拒绝请求时会通知客户端停止上传。

请求流重置会取消其处理器，已缓冲的正文仍计入预算，直到处理器退出。处理器在发送响应头前失败时会在该流上返回
500，发送响应头后失败时会以 `H3_INTERNAL_ERROR` 重置该流。取消使用 `H3_REQUEST_CANCELLED`。
CONNECT 成功后由 DATA 帧承载隧道数据，后续 HEADERS 帧属于协议错误。
使用 [`http::client`](../http/clients.zh.md) 可在多次调用之间复用连接并进行多路复用。

服务端接受 MAX_PUSH_ID，但尚未实现服务器推送。使用 [WebTransport](../webtransport/README.zh.md) 时，启用
`server_options::webtransport` 和 QUIC DATAGRAM 支持，并在 CONNECT 路由上注册 `webtransport::accept_handler`。

## 参见

- 传输层 [QUIC](../quic/README.zh.md)
- [HTTP 消息与 handler](../http/README.zh.md)、[路由](../http/router.zh.md)、[URL 客户端](../http/clients.zh.md)
- [HTTP/2](../http2/README.zh.md)、[协议调优](../../guides/protocol-tuning.zh.md)
- [WebTransport](../webtransport/README.zh.md)、[CONNECT-IP](../proxy/connect-ip.zh.md)
- 教程：[QUIC 与 HTTP/3](../../tutorial/13-quic-and-http3.zh.md)
- [可运行示例](../../../examples/tutorial_http3.cpp)
- [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114)、[RFC 9204](https://www.rfc-editor.org/rfc/rfc9204)

## 代理连接

在 URL 调用中把 `client_options::proxy` 设为 `&chain`，可通过 SOCKS5 UDP ASSOCIATE 或 CONNECT-UDP 承载 QUIC 数据包。
隧道两个方向的 UDP 载荷上限都须达到 1200 字节。[代理选项](../proxy/README.zh.md)

`connection::open_datagrams(request)` 打开承载 RFC 9297 HTTP 数据报的扩展 CONNECT。
在流式处理器中用 `body_writer::accept_datagrams()` 接受隧道。 `datagram_tunnel::send(bytes)` 接受 `std::span<const std::byte>`；`receive()` 以自有的 `std::vector<std::byte>`
返回下一个数据报，隧道结束时返回 `std::nullopt`。除交接接口外，协商了 DATAGRAM 帧的 QUIC 连接
向对端提供 `SETTINGS_H3_DATAGRAM`。要禁用它，把 `quic::transport_options::max_datagram_frame_size`
设为 0，数据报随后以 DATAGRAM Capsule 在请求流上传输。双方都可以在请求流上接收 DATAGRAM Capsule。`max_payload_size()` 已扣除 QUIC DATAGRAM 中
四分之一流 ID 的长度。CONNECT 响应成功后才开始解析 Capsule。如果扩展要求通告 `Capsule-Protocol`，
该字段必须是有效的结构化字段布尔真值。解析器忽略格式正确的参数，并分段跳过未知类型的 Capsule。Capsule 格式有误时，
`datagram_tunnel::receive()` 抛出 `http::protocol_error`，并用 `H3_MESSAGE_ERROR` 重置受影响的流。
收到属于在用请求的数据报，而该请求没有定义数据报语义时，用 `H3_DATAGRAM_ERROR` 重置该流。
与所属流的重置或结束、或与连接关闭一同到达的数据报，仍会在隧道结束前送入隧道。
GOAWAY 会关闭在用的数据报隧道，此时本端发出的重置不计入对端重置预算。见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。
