<!-- source-hash: dbff2a2d7eaf -->
# HTTP/2

[English](README.md) · [参考](../README.zh.md)

## 概述

PACE 支持基于先验知识的明文 TCP HTTP/2，也支持经过校验并协商出 ALPN `h2` 的 TLS。
客户端和服务端共用 [HTTP 消息类型和路由器](../http/README.zh.md)。

| 头文件 | 包配置 |
|:--|:--|
| `<pace/http2.hpp>`（内容在 `<pace/http2/protocol.hpp>`） | `http2 = true`。HTTPS 另需 `tls = true`，主机名解析另需 `dns = true`。 |

PACE 实现 HTTP/2 和 HPACK。C++ 命名模块用户可导入 `pace.http2`。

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
                    auto first = co_await std::move(pending);
                    std::cout << first.body << '\n' << second.body << '\n';
                    co_await connection.close_gracefully();

                    listener.close(); // serve() joins its connections and returns.
                    co_await std::move(server);
                }
            );
        }
    );
}
```

## 类型

### `connection` 和 `request_stream`

把已连接的 TCP 流或已经协商出 `h2` 的 TLS 流交给 `http2::connection(transport, authority, bounds)`；
未协商出 `h2` 的 TLS 流会抛出 `std::invalid_argument`。要在 CONNECT 隧道等其他字节流上运行 HTTP/2，
把独立持有的 `http::tunnel` 交给 `http2::connection(tunnel, authority, scheme, bounds)`。隧道承载已协商出 `h2`
的 TLS 会话时传入 `http::scheme::https`，否则传入 `http::scheme::http`；该值即请求的 `:scheme`。
authority 包含主机和可选端口。所有操作都在传输层所属的 `io_context` 上运行，连接只能在空闲时移动。

用 `co_await connection.request(request)` 取回完整响应。多个协程可以在同一连接上发起独立的流。
请求等待可用的流名额，取消请求时只重置该流。连接不会重发请求。超出 `max_requests_per_connection` 的请求
抛出 `std::logic_error`。`close_gracefully()` 停止接受新请求，
等待现有流结束、缓冲的响应 DATA 被读完后发送 GOAWAY。参数 `linger`（默认 100 ms）限制发出本地关闭后等待传输层对端的时间，
与 `tcp::stream::close_gracefully` 相同；零表示仅发出本地关闭，负数抛出 `std::invalid_argument`。`close()` 会取消未完成的请求并关闭连接，收到对端 GOAWAY 后仍可调用。
GOAWAY 使尚未发送 HEADERS 的请求失败，已接受的流可以完成。
HTTP/2 在 TCP 和 TLS 上传输时都会一起提交帧头和正文片段。TLS 客户端每批最多加密 64 KiB 明文。服务端可按下文条件扩大批次。两端每条记录都遵守协商的大小限制。服务端在加密自有数据前会让其他已就绪的连接先读取请求。借用的 DATA 则在让出执行权前完成加密。
读取时，帧解析器直接借用 TLS 已认证的明文，处理完当前数据后再请求下一批。
空闲的 HTTP/2 连接池在关闭传输前等待当前 TLS 写入结束。
收到对端的正常 GOAWAY 且所有流都已结束后，
传输层关闭期间的 TCP 复位视为关闭完成。

需要流式交换时，将 `http::request_stream` 作为第二个参数传入。该类型与 HTTP/3 共用：

```cpp
struct request_stream // in namespace pace::http
{
    std::function<task<std::string>()> upload;
    streamed_response_handler receive; // task<void>(const response&, body_reader&)
    std::optional<std::size_t> content_length;
    std::function<header_map()> trailers{};
    response_head_handler informational{}; // task<void>(const response&)
};
```

将请求头放入 `http::request`，并将 `request.body` 留空。可选的上传回调返回独立持有的正文分块，
并用空字符串表示结束。可通过 `content_length` 设置上传长度；上传在达到该长度前结束时抛出 `std::invalid_argument`。接收回调拿到最终响应头，通过
`http::body_reader` 读取正文分块。回调可在上传完成前运行。返回结果持有最终响应头和尾部字段，
正文为空。接收回调返回后，库会读完剩余的响应正文。

可设置 `request_stream::trailers` 回调，在上传结束后返回要发送的尾字段。
用 `request_stream::informational` 在最终响应头之前按顺序接收信息性响应头。缓冲式交换也可以单独设置这个回调。
服务端流式处理器可用 `body_writer::inform()` 发送最多八个信息性响应头。尾字段回调的字段规则及大小限制与缓冲模式
相同。`max_body_bytes` 只限制接收的正文，因此不限制客户端上传。

### `client_options` 和 `server_options`

```cpp
struct client_options
{
    const proxy::chain* proxy = nullptr;
    const tls::config* tls = nullptr;
};

struct server_options
{
    limits bounds{};
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(60);
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    http::handler_error_callback on_error{};
};
```

`client_options` 是每个 URL 调用的最后一个参数。`tls` 借用 `https://` 源站的 TLS 配置，默认使用系统信任库。调用将配置复制一份，在副本上设置 ALPN `h2`。
请保持原配置存活且不变直到调用完成。也可以沿用带 `configuration` 参数的重载。同时指定两者或为 `http://` 设置
`tls` 会抛出 `std::invalid_argument`。已建立连接的接口不接收 `client_options`。

`proxy` 让连接经由代理链建立，为空时直接连接。代理链是借用的，
必须比调用活得更久。构建未包含代理模块时，设置 `proxy` 会抛出 `std::errc::not_supported` 的 `std::system_error`。
见[代理连接](#代理连接)。

每个 `serve` 和 `serve_connection` 的最后一个参数都是 `server_options`：

- `bounds`：每条连接的接收上限。
- `idle_timeout`：连接持续这么久没有打开的流后，发送 GOAWAY 平稳关闭。
- `request_timeout`：流打开这么久后请求仍未完整到达时，重置该请求流。CONNECT 请求收到请求头即算完整。
  流式处理器的 `body_reader` 随后以 `http::protocol_error` 失败。
- `send_timeout`：因对端不读取而使响应毫无进展的最长时间，默认 60 秒。有响应数据待发、而自身流量控制窗口在这么久内一直关闭的流
  会被 `RST_STREAM`（`CANCEL`）重置；其他流继续工作，不再有流的连接由 `idle_timeout` 结束。等待连接窗口的流本身不算停滞，
  因为各流轮流共用这个窗口：只有连接窗口在这么久内一直关闭且有数据等待时，服务端才发送 GOAWAY 并重置等待中的流。传输层在这么久内
  没有接收任何排队输出的连接会被关闭，`serve_connection` 抛出错误码为 `std::errc::timed_out` 的 `std::system_error`。
  它衡量的是没有进展的时间，而不是响应的持续时间。检查它的定时器以超时的四分之一为间隔，只在有输出或响应数据等待时运行，
  因此空闲的打开流没有任何开销，到期最多大约晚四分之一个超时被发现。

超时为空表示不限制。设置的超时必须大于零，否则调用抛出 `std::invalid_argument`。

### 上限

| 设置 | 默认值 | 作用范围 |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB | 单流收到的请求头或最终响应头、信息性头部和尾部字段，按名称和值的长度之和加每字段 32 字节计算 |
| `max_header_fields` | 100 | 单流收到的字段数，计数方式相同 |
| `max_trailer_bytes` | 8 KiB | 单流收到的尾字段字节数，计算方式同 `max_header_bytes`，并同时计入该上限 |
| `max_trailer_fields` | 32 | 单流收到的尾字段数，同时计入 `max_header_fields` |
| `max_body_bytes` | 1 MiB | 单流接收的缓冲正文字节数。0 只允许空正文。 |
| `max_streamed_body_bytes` | 未设置 | 每个流式正文可选的接收总字节上限 |
| `max_buffered_body_bytes` | 8 MiB | 单条服务端连接接收缓冲请求正文的总预算，实际值至少为 `max_body_bytes` |
| `max_concurrent_streams` | 100 | 同时打开的流数，也是客户端批量请求的最大数量 |
| `max_requests_per_connection` | 1,000 | 连接生命周期内的请求数 |
| `max_concurrent_handlers` | 100 | 每条服务端连接的 handler 任务数，同时受 `max_concurrent_streams` 限制 |
| `max_informational_responses` | 8 | 一条流在最终响应之前收到的信息性（1xx）响应数 |
| `max_header_block_bytes` | 64 KiB | 一段入站字段块的压缩字节数 |
| `max_header_block_frames` | 16 | 一段入站字段块中的 HEADERS 和 CONTINUATION 帧数 |
| `max_decoded_header_bytes` | 16 KiB | 一段字段块解码后的名称和值的总字节数 |
| `max_dynamic_table_bytes` | 4 KiB | 对端可使用的 HPACK 动态表存储。0 禁用动态表。 |
| `initial_stream_receive_window` | 1 MiB | 每条流的初始 DATA 接收额度，通过 SETTINGS 通告 |
| `connection_receive_window` | 8 MiB | 所有流共享的 DATA 接收额度，启动时通过 WINDOW_UPDATE 提高 |
| `max_resets_per_window` | 100 | 收到的 RST_STREAM，以及因对端错误或请求被拒而发送的重置帧 |
| `max_settings_per_window` | 32 | 接收的 SETTINGS 帧数，包括确认帧 |
| `max_pings_per_window` | 32 | 未达到 DATA 进度条件的 PING 和所有 PING 确认帧 |
| `max_active_pings_per_window` | 4,096 | 活跃传输中全部 PING 的上限，至少为普通上限 |
| `max_empty_frames_per_window` | 100 | 空的非终止 DATA 帧和未知类型的空帧 |
| `abuse_window` | 1 秒 | 以上频率上限的时间窗口 |
| `settings_ack_timeout` | 10 秒 | 等待对端确认本端 SETTINGS 的时限 |
| `max_queued_control_frames` | 1,024 | 对端可让连接排队的控制应答（PING 和 SETTINGS 确认）数 |
| `max_queued_output_bytes` | 256 KiB | 对端不读取时可让连接排队的序列化输出字节数 |

客户端和服务端使用相同的限制。同一连接发送至少 16 KiB DATA，或双向都传输了非空 DATA 后，
允许对端发一次不计入普通额度的带宽探测。每次使用该额度后双向进度同时清零，额度不累积，空帧和填充不计入进度。
这样 grpc-go 在大文件传输和短消息持续交互中都能估算带宽和时延。所有 PING 仍受总量限制，控制应答仍受队列上限限制。
将两项设为相同的值可恢复固定上限。将普通上限设为 0 会禁止所有 PING。更新后请重新编译使用 `http2::limits` 的程序。

所有上限都约束连接接收的内容。流和 handler 的并发上限必须在 1–10,000 之间。头部、请求、字段块上限以及时间间隔
必须大于零，否则接收这些上限的调用抛出 `std::invalid_argument`。
帧频率上限为零时不允许接收该类帧。连接检测到滥用时发送带 `ENHANCE_YOUR_CALM` 的 GOAWAY，
未收到 SETTINGS 确认时发送 `SETTINGS_TIMEOUT`。动态表和解码大小的上限共同限制 HPACK 内存占用。
两个后端都以禁止索引的字面量形式编码 Authorization、Proxy-Authorization、Cookie、Set-Cookie 和
设置了 `header_field::never_index` 的字段，并在接收时保留该标记。

接收窗口必须能用 31 位表示。连接窗口最小为 65,535 字节。应用读取或流丢弃 DATA 后才返还流式正文的
接收额度。

客户端在每条连接上最多可打开 `max_concurrent_streams` 条流，同时受对端的流数限制。收到的每个缓冲响应的正文上限为
`max_body_bytes`。HTTP/1 的一次性 URL 调用协商为 HTTP/2 时会沿用配置的 `max_body_bytes`。

服务端连接接收缓冲请求正文的实际总预算取 `max_body_bytes` 和 `max_buffered_body_bytes` 中的较大值。
处理器运行期间，即使流被重置，缓冲的正文仍计入预算。缓冲合法请求时若总预算耗尽，服务端会在调用
处理器前以 `REFUSED_STREAM` 重置该流。客户端可以在其他流上重试该请求。正文超出单流上限或尾字段无效时，
服务端以 `PROTOCOL_ERROR` 重置该流。参见 [RFC 9113 §8.7](https://www.rfc-editor.org/rfc/rfc9113#section-8.7)。

请求超过连接生命周期内的总量上限时，服务端发送 `GOAWAY(NO_ERROR)`，以 `REFUSED_STREAM` 拒绝新流，
并继续处理已接受的流。超出重置帧预算或填满控制帧队列时，服务端可能以 `ENHANCE_YOUR_CALM` 结束连接。

流式处理器可在读完请求前发送 204 等无正文的响应，并继续读取输入直至上传结束。

### HTTP/2 上的消息字段

`http::request` 和 `http::response` 由 HTTP/1.1、HTTP/2 和 HTTP/3 共用。在 HTTP/2 上：

- 收到的消息 `version` 为 `"HTTP/2"`。头部名称以小写发送。
- `request.early_data` 始终为 false：HTTP/2 服务端不接受 TLS 早期数据。
- `authority` 参数（或 URL）提供 `:authority`；请求的 `target` 提供 `:path`。target 以 `/` 开头；只有
  `OPTIONS` 可以使用 `*`。扩展 CONNECT 通过 `request.connect_protocol` 提供 `:protocol`。
- `headers` 中的 `Content-Length` 和 `Host` 字段会被生成的帧信息和 authority 取代。请求的 `Content-Type` 放在
  `headers` 中。收到的响应把 Content-Type 放在 `response.content_type` 而不是 `headers` 中。服务端发送
  `response.content_type`，响应的 `headers` 中若有 Content-Type 字段则以第一个取代它；204 响应不发送。除非 `headers`
  中已有 `date`（有多个时只发送第一个），服务端会为每个最终响应添加 `date` 字段。同一秒内重复发送相同的响应头时，
  若 HPACK 动态表容量至少为 512 字节，服务端可以索引自己生成的日期。应用提供的日期仍按字面量发送。
  接受 CONNECT 的响应按原样发送。
- 连接级字段（`Connection`、`Keep-Alive`、`Proxy-Connection`、`Transfer-Encoding`、`Upgrade`）以及值不是
  `trailers` 的 `TE` 会被拒绝。
- `request.keep_alive`、`request.chunked`、`response.close`、`response.chunked` 以及发出消息的 `version` 都被忽略：
  HTTP/2 有自己的分帧和流生命周期。特别是 `response.close` 不会关闭连接。
- 支持发送和接收 trailers。HEAD 请求以及 204、205、304 响应不带消息体。
- `TE: trailers` 仅允许出现在请求头中。服务端在分派前用 `; ` 拼接收到的 Cookie 字段。

## 函数

### 兼容客户端

```cpp
task<std::vector<http::response>> async_exchange(tcp::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
task<std::vector<http::response>> async_exchange(tls::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

批量发送请求，每个请求占用一个流，并按请求顺序返回响应，与各流完成的顺序无关。调用接管 `transport`，并在
这批请求结束后关闭它。`authority` 是 HTTP authority（主机及可选端口），与传输层所连接的地址无关。一批必须包含
1 到 `max_concurrent_streams` 个请求，并且不超过 `max_requests_per_connection`。打开流时遵守对端的并发流数限制。
任何一个流失败、被重置或不完整，整个调用都会抛出异常，不返回部分结果，也不会重试。

TCP 形式使用 HTTP/2 prior knowledge：直接以连接前言开始，不经过 HTTP/1.1 `Upgrade: h2c`。TLS 形式（`tls = true`）
要求流已完成验证握手并协商出 ALPN `h2`：连接前用 `alpn = {"h2"}` 配置客户端 `tls::config`。

```cpp
template <class Transport> // tcp::stream, or tls::stream with tls = true
task<http::response> async_get(Transport transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

只含一个 `GET target` 的批量请求。返回该响应，之后关闭连接。新的多路复用代码请使用 `connection::request()`。参见[迁移指南](../../migration/0.6-to-1.0.zh.md)。

### 服务端

```cpp
task<void> serve_connection(tcp::stream transport, http::handler handle, server_options options = {});
task<void> serve_connection(tls::stream transport, http::handler handle, server_options options = {});
```

服务一条连接。调用接管 `transport`。TLS 形式要求握手已完成并协商出 `h2`，否则抛出 `std::invalid_argument`。
handler 抛出的异常在其所在流上变为 500 响应。对端结束连接时，或空闲超过 `idle_timeout` 的连接在 GOAWAY 后关闭时，
调用返回。传输错误、对端协议错误和取消会传播给调用方。

服务端在接入的 TCP 连接上启用 `TCP_NODELAY`，包括 TLS 使用的底层 TCP 连接。
这样，发出短控制帧之后可以立即发送其他流的响应，无需等待对端延迟确认。TLS 使用其他传输时保持原有行为。

```cpp
task<void> serve(tcp::listener& listener, http::handler handle, server_options options = {});
task<void> serve(tcp::listener& listener, const tls::config& configuration, http::handler handle,
                 server_options options = {});
```

接受连接并逐一服务，直到 `listener` 被关闭或调用被取消；随后取消并等待所有已接受的连接结束，再正常返回。失败的
连接（TLS 形式中还包括失败的握手）只结束它自己。TLS 形式用 `configuration` 完成每次握手，该配置必须带有证书和
ALPN `{"h2"}`。

`http::handler` 持有缓冲式可调用对象、流式可调用对象或路由器；见[路由](../http/router.zh.md)。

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

// With tls = true: the caller's TLS configuration, for https:// only.
task<http::response> async_fetch(io_context& io, const tls::config& configuration, std::string url,
                                 http::request outgoing, limits bounds = {}, client_options options = {});
task<http::response> async_get(io_context& io, const tls::config& configuration, std::string url,
                               limits bounds = {}, client_options options = {});
[[nodiscard]] http::response fetch(const tls::config& configuration, std::string url, http::request outgoing,
                                   blocking_options wait = {}, limits bounds = {}, client_options options = {});
[[nodiscard]] http::response get(const tls::config& configuration, std::string url, blocking_options wait = {},
                                 limits bounds = {}, client_options options = {});
```

每次调用打开一条连接，发送一个请求并返回其响应。`http://` URL 使用 prior knowledge；`https://` URL 默认使用系统信任库
和 ALPN `h2` 的 TLS（未启用 `tls = true` 时，`https://` URL 会抛出 `std::errc::not_supported` 的
`std::system_error`）。`io` 必须比返回的
task 活得更久。这些调用与
HTTP/1、HTTP/3 的 URL 客户端共用 URL、请求和截止时间规则，见 [URL 客户端](../http/clients.zh.md)。阻塞形式在私有
context 上运行，在 PACE context 内调用会抛出 `std::logic_error`。

## 错误

可通过 `server_options::on_error` 注册[处理函数异常回调](../http/README.zh.md)。下文描述默认行为。

| 情况 | 异常 |
|:--|:--|
| 无效的 `limits` 或 `server_options`、空 authority、批量为空或过大、无效请求或发出的头部、批量中的 `CONNECT` | `std::invalid_argument` |
| 发出的头部超出 `max_header_bytes` 或 `max_header_fields`、上传短于其 `content_length` | `std::invalid_argument` |
| TLS 传输未协商 ALPN `h2` | `std::invalid_argument` |
| 对端使用 `REFUSED_STREAM` 拒绝了尚未处理的请求，或 GOAWAY 使连接在请求发出前退役 | `http::request_refused`，派生自 `http::protocol_error` |
| 对端协议错误、流被重置或不完整、收到的头部、尾字段或缓冲正文超出上限 | `http::protocol_error` |
| 收到的流式正文超出 `max_streamed_body_bytes` | `http::protocol_error`，`std::errc::message_size` |
| 服务端：请求在输入结束时被截断，或之后响应输出被阻塞 | `http::protocol_error` |
| 在 `connection` 上超出 `max_requests_per_connection` 的请求、从其他 context 调用 | `std::logic_error` |
| 取消，或 context 已停止 | `std::system_error`，`std::errc::operation_canceled` |
| 套接字和 TLS 错误 | 传输层抛出的 `std::system_error` |

`http::protocol_error` 派生自 `std::system_error`。其错误码等于 `std::errc::protocol_error`，对端超出上限时等于
`std::errc::message_size`。应先于 `std::system_error` 捕获它。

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
- 流重置会丢弃待发送的响应并取消该流的处理器。处理器退出前，仍占用槽位，已缓冲的正文也仍计入预算。

## 流量控制

服务端在连接所属的事件循环上启动缓冲处理器。立即完成的处理器可以赶上本轮发送，挂起的处理器保留自己的取消令牌和并发名额。
使用明文 TCP 时，服务端可以通过一次向量写入发送帧头和流控额度允许的正文片段。即使只写出一部分数据或流被重置，发送批次仍持有这些字节。
每批最多保留 64 KiB 正文存储，同时受 `max_queued_output_bytes` 限制。正文分配的空间超过该额度时，将获准发送的部分复制到连续的帧缓冲区。若初始请求字段块的字节完全相同，
HPACK 解码状态及 END_STREAM 标志也相同，服务端可复用已验证的字段。若连续应答的协议管理字段相同，且编码表仍然有效，
服务端可以复用这些字段的 HPACK 编码。

对于明文 HTTP/2 和 TLS 上的流式响应，服务端可从进行中的 `body_writer::write` 借用数据。
请在写入返回前保持源数据有效且不变。明文 TCP 可以将较大的 DATA 片段直接与帧头一起发送。
如果套接字只能写出一部分数据或暂时不可写，服务端会在让出执行权前复制仍需重试的借用帧。
一次读取暂时无数据时，服务端最多再执行七轮大块写入就会重新检查输入。写入停顿时会在等待前检查输入。
CONNECT 仍按隧道处理。如果待命的写协程能在挂起前完成整批加密，TLS 服务端可以借用大块 DATA，并自行保存剩余部分。
服务端每批 TLS 写入的明文额度从 64 KiB 开始。如果同一批中已有两条不同的流各提供了至少一帧
正文不小于 8 KiB 的 DATA，并且 TCP 上的 TLS 1.3 写协程已待命、记录支持完整大小、输出队列上限
至少为 128 KiB，额度可扩大至 128 KiB。写入不会等待凑满整批，选帧仍遵循原有优先级和公平调度规则。
额度计算包括已排队的控制帧、
聚集写入的正文和下一帧的 9 字节帧头。只有正文消耗流控额度。

使用 OpenSSL 时，对于至少 8 KiB、无填充的 TLS 1.3 应用数据记录，可以直接从 2 到 5 个输入片段加密到输出缓冲区。
这些片段共用一个记录头和认证标签。片段更多时以及使用 AWS-LC 时，仍先合并成连续数据。两条路径都遵守协商的记录大小限制。

当 HTTP/1 上游的定长响应正文不超过 4 KiB 且一次读全时，网关可以在响应头仍待发送时把正文交给 HTTP/2 流持有，
省去再次唤醒写入方的开销。保留的字符串容量最多为 8 KiB。即使对端分多次授予流控额度，END_STREAM 也随最后一帧
DATA 发出。

HTTP/2 网关首次从明文 HTTP/1 上游读取最多 5,104 字节。较长的响应头可分次读取，仍受配置的头部上限约束。
分发请求时，若连接只有一个流，网关选用 64 KiB 接收窗口，每次最多读 65,500 字节。多流时选用 32 KiB 窗口，
每次最多读 32,750 字节。两块这样的正文加四个 DATA 帧头恰好装入一次 64 KiB 写入。

定长正文达到所选单次读取上限时，网关先转发随响应头读到的正文，随后复用该窗口。借用的片段耗尽后，
调度器可以先服务其他就绪流。下游写入返回后才能覆盖窗口。每个 worker 每档最多保留一个空闲窗口。
使用 epoll 时，若读取会阻塞，网关会在等待前归还窗口。
最后一次读取止于声明的正文长度。无需填充缓存时，最后一个带正文的 DATA 帧可以直接携带 END_STREAM。
填充缓存时，网关会在下一次读取前复制需要缓存的内容。

[流式路由](../http/router.zh.md)依据流控额度读取请求正文和写入响应。响应开始前 handler 失败会返回 500。
响应开始后服务端会发送 `RST_STREAM(INTERNAL_ERROR)`。TCP 半关闭后，收到完整请求的流仍可使用已有额度发送响应。
使用 [`http::client`](../http/clients.zh.md) 按源复用会话。

## 优先级与扩展 CONNECT

原生调度器从 `Priority` 字段和收到的 `PRIORITY_UPDATE` 帧读取 RFC 9218 的紧急程度
`u=0` 至 `u=7` 和增量标志 `i`，默认紧急程度为 3。同优先级的非增量正文按流顺序发送，
增量正文共享可用的流控额度。每发送 64 KiB DATA，调度器会让等待最久且可写的流发送一帧。
旧式 PRIORITY 帧不影响调度。

为 `/` 注册流式 `CONNECT` 处理器即可接收普通 CONNECT。请求的 authority 必须明确写出目标主机和端口，
供处理器做访问检查。有 TLS SNI 时据此选择虚拟主机，否则使用默认路由表。
扩展 CONNECT 按目标路径路由，协议 token 位于 `request.connect_protocol`。服务端通告
`SETTINGS_ENABLE_CONNECT_PROTOCOL`，客户端收到该设置后才发起扩展 CONNECT。

两种请求都用 `co_await writer.accept_tunnel()` 发送成功应答头并取得 `http::tunnel`。
`shutdown_write()` 在该方向发送 END_STREAM，仍可读取反方向的数据。应用消费数据后才返还额度。
处理器返回或取消前应等待隧道操作结束。拒绝隧道时，用 `writer.start()` 发送非 2xx 应答。
隧道建立后仍受流控约束，HTTP 正文总量上限不再适用。对端重置已接受的隧道后，读写都会抛出错误码为
`std::errc::connection_reset` 的 `std::system_error`。服务端已接受的隧道发生传输错误时，发送
`RST_STREAM(CONNECT_ERROR)`。[RFC 9113 §8.5](https://www.rfc-editor.org/rfc/rfc9113.html#section-8.5)

用 `http2::serve_connection()` 可在 CONNECT 隧道上通过协商了 ALPN `h2` 的 TLS 流提供 HTTP/2 服务。
请求的连接信息包含 SNI；传输没有 TCP 地址时，两端地址留空。

客户端用 `co_await connection.open_tunnel(request)` 打开隧道。普通 CONNECT 使用连接构造器中的 authority
指定目标。扩展 CONNECT 还需填写目标路径与协议。使用隧道期间连接必须保持有效。WebSocket 帧可交给
[WebSocket 传输适配器](../websocket/README.zh.md#http2)。

HTTP/2 流式应答可以在交换末尾发送确定的 trailer。例如，写完最后一段数据后，调用
`co_await writer.finish({{"grpc-status", "0"}})`。客户端读到 EOF 后即可取得 trailer。结束应答后，处理器仍可
继续读取请求。明文 TCP 上的 HTTP/2 使用 prior knowledge。

## 本地性能测试

使用 `--protocol_benchmarks=y` 构建后，可通过 `pace_protocol_multiplex --protocol h2 --rtt-ms 20`
给回环连接增加 20 ms 往返延迟。加上 `--h2-window 65535` 可对照使用 65,535 字节流窗口和连接窗口的结果。

## 参见

- [HTTP 消息与 handler](../http/README.zh.md)、[路由](../http/router.zh.md)、[URL 客户端](../http/clients.zh.md)
- [HTTP/1](../http1/README.zh.md)、[HTTP/3](../http3/README.zh.md)、[TLS](../tls/README.zh.md)
- [协议调优](../../guides/protocol-tuning.zh.md)
- 教程：[HTTP/2](../../tutorial/12-http2.zh.md)
- [可运行示例](../../../examples/tutorial_http2.cpp)
- [RFC 9113](https://www.rfc-editor.org/rfc/rfc9113)

## 代理连接

在 URL 调用中把 `client_options::proxy` 设为 `&chain`，即可通过 TCP 隧道使用 HTTP/2。HTTPS 请求在隧道内验证源站。 [代理选项](../proxy/README.zh.md)

## 数据报隧道

对端启用 `SETTINGS_ENABLE_CONNECT_PROTOCOL` 后，`connection::open_datagrams(request)` 可以打开扩展 CONNECT。
流式处理器用 `body_writer::accept_datagrams()` 接受隧道。 `datagram_tunnel::send(bytes)` 接受 `std::span<const std::byte>`；`receive()` 以自有的 `std::vector<std::byte>`
返回下一个数据报，隧道结束时返回 `std::nullopt`。HTTP/2 在请求流上用 DATAGRAM Capsule
承载 HTTP 数据报。DATAGRAM Capsule 的值最多 65,528 字节，未知类型会分段跳过。Capsule 格式有误时，
`datagram_tunnel::receive()` 抛出 `http::protocol_error`，服务端用 `PROTOCOL_ERROR` 重置流。
数据报处理器退出时，如果请求方向仍开着，HTTP/2 会用 `CANCEL` 重置流。见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。
