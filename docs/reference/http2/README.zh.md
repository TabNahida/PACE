<!-- source-hash: f17c1d2a44e4 -->
# HTTP/2

[English](README.md) · [参考](../README.zh.md)

## 概述

PACE 支持基于先验知识的明文 TCP HTTP/2，也支持经过校验并协商出 ALPN `h2` 的 TLS。
客户端和服务端共用 [HTTP 消息类型和路由器](../http/README.zh.md)。

| 头文件 | 包配置 |
|:--|:--|
| `<pace/http2.hpp>` | `http2 = true`。HTTPS 另需 `tls = true`，主机名解析另需 `dns = true`。 |

默认的 `http2_backend = "native"` 使用 PACE 的 HTTP/2 引擎和 HPACK 编解码器。也可以选择
`http2_backend = "nghttp2"` 使用 nghttp2 1.70.0，连接 API 相同。C++ 命名模块用户可导入 `pace.http2`。

## 概要

```cpp
#include <pace/http2.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello, " + request.target + "!");
}

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(pace::http2::serve(listener, hello));

                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()), "localhost"
                    );
                    pace::http::request one;
                    one.method = "GET";
                    one.target = "/one";
                    pace::http::request two = one;
                    two.target = "/two";
                    auto pending = group.spawn(connection.request(std::move(one)));
                    auto second = co_await connection.request(std::move(two));
                    auto first = co_await pending;
                    std::cout << first.body << '\n' << second.body << '\n';
                    co_await connection.close_gracefully();

                    listener.close(); // serve() joins its connections and returns.
                    co_await server;
                }
            );
        }
    );
}
```

## 类型

### `connection` 和 `request_stream`

把已连接的 TCP 流或已经协商出 `h2` 的 TLS 流交给 `http2::connection(transport, authority, bounds)`。
authority 包含主机和可选端口。所有操作都在传输层所属的 `io_context` 上运行。

用 `co_await connection.request(request)` 取回完整响应。多个协程可以在同一连接上发起独立的流。
请求等待可用的流名额，取消请求时只重置该流。连接不会重发请求。`close_gracefully()` 停止接受新请求，
等待现有流结束后发送 GOAWAY。`close()` 取消未完成的请求并关闭连接。

需要流式交换时，将 `request_stream` 作为第二个参数传入。

```cpp
struct request_stream
{
    std::function<task<std::string>()> upload;
    std::function<task<void>(const http::response&, http::body_reader&)> receive;
    std::optional<std::size_t> content_length;
};
```

将请求头放入 `http::request`，并将 `request.body` 留空。可选的上传回调返回独立持有的正文分块，
并用空字符串表示结束。可通过 `content_length` 设置上传长度。接收回调拿到最终响应头，通过
`http::body_reader` 读取正文分块。回调可在上传完成前运行。返回结果持有最终响应头和尾部字段，
正文为空。接收回调返回后，库会读完剩余的响应正文。

### 上限

| 设置 | 默认值 | 作用范围 |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB | 单流的初始头部、信息性头部和尾部字段，按名称和值的长度之和加每字段 32 字节计算 |
| `max_header_fields` | 100 | 单流字段数 |
| `max_body_bytes` | 1 MiB | 单流单方向的正文总字节数，包括流式正文。0 只允许空正文。 |
| `max_concurrent_streams` | 100 | 同时打开的流数 |
| `max_requests_per_connection` | 1,000 | 连接生命周期内接受的请求数 |
| `max_concurrent_handlers` | 100 | 每条服务端连接的 handler 任务数，同时受 `max_concurrent_streams` 限制 |
| `max_header_block_bytes` | 64 KiB | 一段入站字段块的压缩字节数 |
| `max_header_block_frames` | 16 | 一段入站字段块中的 HEADERS 和 CONTINUATION 帧数 |
| `max_decoded_header_bytes` | 16 KiB | 一段字段块解码后的名称和值的总字节数 |
| `max_dynamic_table_bytes` | 4 KiB | HPACK 动态表容量。0 禁用动态表。 |
| `max_resets_per_window` | 100 | 接收的 RST_STREAM 帧数 |
| `max_settings_per_window` | 32 | 接收的 SETTINGS 帧数，包括确认帧 |
| `max_pings_per_window` | 32 | 接收的 PING 帧数，包括确认帧 |
| `max_empty_frames_per_window` | 100 | 空的非终止 DATA 帧和未知类型的空帧 |
| `abuse_window` | 1 秒 | 帧计数的时间窗口 |
| `settings_ack_timeout` | 10 秒 | 等待对端确认本端 SETTINGS 的时限 |

流和 handler 的并发上限必须在 1–10,000 之间。头部、请求、字段块上限以及时间间隔必须大于零。
帧频率上限为零时不允许接收该类帧。连接检测到滥用时发送带 `ENHANCE_YOUR_CALM` 的 GOAWAY，
未收到 SETTINGS 确认时发送 `SETTINGS_TIMEOUT`。动态表和解码大小的上限共同限制 HPACK 内存占用。
两个后端都以禁止索引的字面量形式编码 Authorization、Proxy-Authorization、Cookie 和 Set-Cookie。

### HTTP/2 上的消息字段

`http::request` 和 `http::response` 由 HTTP/1.1、HTTP/2 和 HTTP/3 共用。在 HTTP/2 上：

- 收到的消息 `version` 为 `"HTTP/2"`。头部名称以小写发送。
- `authority` 参数（或 URL）提供 `:authority`；请求的 `target` 提供 `:path`。target 以 `/` 开头；只有
  `OPTIONS` 可以使用 `*`。扩展 CONNECT 通过 `request.connect_protocol` 提供 `:protocol`。
- `headers` 中的 `Content-Length` 和 `Host` 字段会被生成的帧信息和 authority 取代。请求的 `Content-Type` 头部
  会保留；响应的 Content-Type 取自 `response.content_type`。
- 连接级字段（`Connection`、`Keep-Alive`、`Proxy-Connection`、`Transfer-Encoding`、`Upgrade`）以及值不是
  `trailers` 的 `TE` 会被拒绝。
- `request.keep_alive`、`request.chunked`、`response.close`、`response.chunked` 以及发出消息的 `version` 都被忽略：
  HTTP/2 有自己的分帧和流生命周期。特别是 `response.close` 不会关闭连接。
- 支持发送和接收 trailers。HEAD 请求以及 204、205、304 响应不带消息体。

## 函数

### 兼容客户端

```cpp
task<std::vector<http::response>> async_exchange(tcp::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
task<std::vector<http::response>> async_exchange(tls::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

一次发送整批请求，每个请求占用一个流，并按请求顺序返回响应，与各流完成的顺序无关。调用接管 `transport`，并在
这批请求结束后关闭它。`authority` 是 HTTP authority（主机及可选端口），与传输层所连接的地址无关。一批必须包含
1 到 `max_concurrent_streams` 个请求，并且不超过 `max_requests_per_connection`。任何一个流失败、被重置或不完整，
整个调用都会抛出异常：没有部分结果，也不会重试。

TCP 形式使用 HTTP/2 prior knowledge：直接以连接前言开始，不经过 HTTP/1.1 `Upgrade: h2c`。TLS 形式（`tls = true`）
要求流已完成验证握手并协商出 ALPN `h2`：连接前用 `set_alpn_protocols({"h2"})` 配置客户端 `tls::context`。

```cpp
template <class Transport> // tcp::stream, or tls::stream with tls = true
task<http::response> async_get(Transport transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

只含一个 `GET target` 的批量请求。返回该响应，之后关闭连接。新的多路复用代码请使用 `connection::request()`。参见[迁移指南](../../migration/0.6-to-1.0.zh.md)。

### 服务端

```cpp
task<void> serve_connection(tcp::stream transport, http::handler handle, limits bounds = {});
task<void> serve_connection(tls::stream transport, http::handler handle, limits bounds = {});
```

服务一条连接，直到对端结束或连接失败。调用接管 `transport`。TLS 形式要求握手已完成并协商出 `h2`。错误和取消
传播给调用方。

```cpp
task<void> serve(tcp::listener& listener, http::handler handle, limits bounds = {});
task<void> serve(tcp::listener& listener, const tls::context& configuration, http::handler handle,
                 limits bounds = {});
```

接受连接并逐一服务，直到 `listener` 被关闭或调用被取消；随后取消并等待所有已接受的连接结束，再正常返回。失败的
连接（TLS 形式中还包括失败的握手）只结束它自己。TLS 形式用 `configuration` 完成每次握手，该配置必须带有证书和
ALPN `{"h2"}`。

`http::handler` 是 `std::function<task<http::response>(http::request)>`；用路由器构造 handler 见
[路由](../http/router.zh.md)。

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

// With tls = true: the caller's TLS configuration, for https:// only.
task<http::response> async_fetch(io_context&, const tls::context&, std::string url, http::request,
                                 limits bounds = {});
task<http::response> async_get(io_context& io, const tls::context& trust, std::string url, limits bounds = {});
http::response fetch(const tls::context& trust, std::string url, http::request request,
                     blocking_options wait = {}, limits bounds = {});
http::response get(const tls::context& trust, std::string url, blocking_options wait = {}, limits bounds = {});
```

每次调用打开一条连接，发送一个请求并返回其响应。`http://` URL 使用 prior knowledge；`https://` URL 使用系统信任库
和 ALPN `h2` 的 TLS（未启用 `tls = true` 时，`https://` URL 会抛出 `std::errc::not_supported` 的
`std::system_error`）。调用方提供的 `tls::context` 必须自行设置 ALPN `{"h2"}`，并比调用活得更久。这些调用与
HTTP/1、HTTP/3 的 URL 客户端共用 URL、请求和截止时间规则，见 [URL 客户端](../http/clients.zh.md)。阻塞形式在私有
context 上运行，在 PACE context 内调用会抛出 `std::logic_error`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 无效的 `limits`、空 authority、批量为空或过大、无效请求或发出的头部、`CONNECT` | `std::invalid_argument` |
| 发出的头部超出上限 | `std::length_error` |
| TLS 传输未协商 ALPN `h2`、对端协议错误、流被重置或不完整、GOAWAY 拒绝了某个请求 | `std::runtime_error` |
| 收到的头部或消息体超出上限 | `std::length_error`；连接失败 |
| 服务端：请求在输入结束时被截断，或之后响应输出被阻塞 | `http::protocol_error` |
| 从其他 context 调用 | `std::logic_error` |
| 取消，或 context 已停止 | `std::system_error`，`std::errc::operation_canceled` |
| 套接字和 TLS 错误 | 传输层抛出的 `std::system_error` |

handler 抛出异常时，该流得到 `500 Internal Server Error` 响应，连接继续工作。handler 被取消不会转换成响应。
`serve()` 隔离各个已接受的连接，因此这些错误不会到达其调用方；`serve_connection()` 和 `async_exchange()` 会传播它们。

## 线程与并发

- 所有调用都在拥有传输层的 context 上运行；一条连接由一个协程驱动，它独占 协议会话和传输层。
- 在一条连接内，已完整接收的请求并发运行各自的 handler，最多
  `min(max_concurrent_handlers, max_concurrent_streams)` 个。挂起等待异步 I/O 的 handler 不会阻塞其他流或协议推进，
  handler 完成时会唤醒驱动协程，无需轮询。这是单个 context 上的协作式并发，不是并行的 CPU 计算：执行同步工作的
  handler 会阻塞 context。请求之间共享的 handler 状态必须能容忍协程交错执行。
- handler 槽位已满时，就绪的请求在流上限之内等待；不存在无界队列。响应可能乱序完成。
- TCP 输入正常结束后，已完整接收的请求仍会运行，其响应使用对端剩余的流量控制额度；被截断的请求使连接失败，需要
  更多额度的响应也会失败，而不是一直等待。

## 生命周期与所有权

- `async_exchange`、`async_get`、`serve_connection` 和 URL 客户端接管各自的传输层，并在完成前关闭它。
- `serve()` 借用 `listener`，TLS 形式还借用 `configuration`：两者都必须比调用活得更久。关闭监听器会在 `serve()`
  返回前取消并等待所有已接受的连接；停止 context 还会取消其上无关的工作。
- 连接结束时，排队中的请求被丢弃，正在运行的 handler 被取消，并在调用返回前等待它们结束。handler 内的 PACE 等待
  会自动观察到这一取消；自定义 awaiter 必须参与[取消](../runtime/structured-concurrency.zh.md)。handler 捕获的
  一切都必须保持有效直到那时。
- 被重置的流会丢弃其待发送的响应，但它的 handler 在结束前仍占用槽位。

## 流量控制

[流式路由](../http/router.zh.md)依据流控额度读取请求正文和写入响应。响应开始前 handler 失败会返回 500。
响应开始后服务端会发送 `RST_STREAM(INTERNAL_ERROR)`。TCP 半关闭后，收到完整请求的流仍可使用已有额度发送响应。
使用 [`http::client`](../http/clients.zh.md) 按源复用会话。

## 优先级与扩展 CONNECT

原生调度器从 `Priority` 字段和收到的 `PRIORITY_UPDATE` 帧读取 RFC 9218 的紧急程度
`u=0` 至 `u=7` 和增量标志 `i`，默认紧急程度为 3。同优先级的非增量正文按流顺序发送，
增量正文共享可用的流控额度。旧式 PRIORITY 帧不影响调度。

服务端通告 `SETTINGS_ENABLE_CONNECT_PROTOCOL`。建立隧道时，使用流式 `CONNECT` 请求，
填写目标路径和 `request.connect_protocol`。客户端收到对端的设置后才发送该请求。服务端应为目标路径注册
流式 CONNECT handler。成功响应后，两端通过 DATA 帧双向传输字节。参见
[WebSocket 传输](../websocket/README.zh.md#http2)中的 RFC 8441 用法。

明文 TCP 使用基于先验知识的 HTTP/2。此 API 的范围不包括 HTTP/1.1 `Upgrade: h2c`、传统 CONNECT 和服务端推送。

## 参见

- [HTTP 消息与 handler](../http/README.zh.md)、[路由](../http/router.zh.md)、[URL 客户端](../http/clients.zh.md)
- [HTTP/1](../http1/README.zh.md)、[HTTP/3](../http3/README.zh.md)、[TLS](../tls/README.zh.md)
- [协议调优](../../guides/protocol-tuning.zh.md)
- 教程：[HTTP/2](../../tutorial/12-http2.zh.md)
- [可运行示例](../../../examples/tutorial_http2.cpp)
- [RFC 9113](https://www.rfc-editor.org/rfc/rfc9113)

## 代理连接

在 URL 客户端的 limits 中设置 `.proxy = &chain` 即可通过 TCP 隧道使用 HTTP/2。HTTPS 请求在隧道内验证源站。 [代理选项](../proxy/README.zh.md)
