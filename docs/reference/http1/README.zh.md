<!-- source-hash: b5f775fae0eb -->
# HTTP/1

[English](README.md) · [参考](../README.zh.md)

## 概述

基于 TCP 和 TLS 的 HTTP/1.0 与 HTTP/1.1：服务器、持久连接客户端、一次性调用与 URL 客户端、正向代理服务器，以及小巧的 `http1::app`。内置 Content-Length 与 chunked 分帧、trailer、keep-alive 和严格的分帧校验。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http1.hpp>`（内容在 `<pace/http1/protocol.hpp>`、`<pace/http1/forward_proxy.hpp>` 和 `<pace/http1/app.hpp>`） | `http1`（默认开启） |

具名模块为 `pace.http1`。名字位于命名空间 `pace::http1`，与 `pace::http2`、`pace::http3` 一样；本模块使用的、与协议无关的[消息和路由器](../http/README.zh.md)仍在 `pace::http` 中。构建同时启用 `tls = true`（`PACE_HAS_TLS`）时才有 HTTPS 重载；URL 中使用主机名需要 `dns = true`。库 `pace_http1` 还包含[网关服务](../gateway/README.zh.md)，由 `<pace/gateway.hpp>` 声明；`<pace/http1.hpp>` 不包含它们。

| 页面 | 内容 |
|:--|:--|
| 本页 | HTTP/1 如何写出和读取消息、`limits`，以及服务器和客户端共用的分帧规则与错误 |
| [服务器](server.zh.md) | `serve`、`serve_connection`、`server_options`、准入、流式响应、超时 |
| [正向代理](forward-proxy.zh.md) | `serve_proxy`：把每个会话交给应用的 HTTP 正向代理服务器（CONNECT 与绝对形式请求、Basic 代理认证） |
| [客户端](client.zh.md) | `connection`、`secure_connection`、`client_options`、一次性调用、URL 调用、HTTPS 重载 |
| [应用](app.zh.md) | `http1::app`：用几行代码完成路由、挂载和代理的 HTTP/1 专用服务器；[`http::app`](../http/app.zh.md) 另外支持 HTTP/2、HTTP/3、TLS 监听器和站点 |

客户端和缓冲式处理器交换的是完整消息。流式正文、服务器发送的信息性（1xx）响应、`CONNECT` 隧道和 `Upgrade` 只对服务器上的[流式处理器](server.zh.md#流式响应)开放。服务器会应答 `Expect: 100-continue`；客户端不发送它，双方都不实现内容编码（压缩）。[WebSocket](../websocket/README.zh.md)、[HTTP/2](../http2/README.zh.md) 和 [HTTP/3](../http3/README.zh.md) 各有自己的模块；除了可能改用 HTTP/2 应答的 HTTPS URL 调用（见[客户端页面](client.zh.md)），本模块既不协商也不升级到这些协议。

## 概要

```cpp
#include <pace/http1.hpp>

#include <stdexcept>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello from " + request.target + "\n");
}

pace::task<void> check(pace::io_context& io, pace::tcp::endpoint endpoint)
{
    auto reply = co_await pace::http1::async_get(io, endpoint, "/PACE");
    io.stop();
    if (reply.body != "Hello from /PACE\n")
    {
        throw std::runtime_error("unexpected reply");
    }
}

int main()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    io.spawn(pace::http1::serve(listener, hello));
    io.spawn(check(io, listener.local_endpoint()));
    io.run();
}
```

## 类型

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_header_fields = 100;
    std::size_t max_trailer_bytes = std::size_t{8} * 1024;
    std::size_t max_trailer_fields = 32;
    std::size_t max_chunk_line_bytes = 1024;
    std::size_t max_chunks = 65536;
    std::size_t max_informational_responses = 8;
    std::optional<std::size_t> max_streamed_body_bytes{};
};
```

服务器或客户端所接收内容的上限。它们不限制应用自己构造的消息，也不限制总内存、连接数或连接存活时间（后者见服务器的[截止时间](server.zh.md)）。

| 成员 | 限制对象 | 适用方 |
|:--|:--|:--|
| `max_header_bytes` | 起始行和头部字段，包括最后的空行 | 双方 |
| `max_body_bytes` | 缓冲正文去除分帧后的字节数，涵盖 Content-Length、分块和连接结束 | 双方 |
| `max_streamed_body_bytes` | 流式路由中每个方向的可选总字节上限，默认未设置 | 服务端 |
| `max_requests_per_connection` | 一条连接上服务的请求数；最后一个允许的响应会关闭连接 | 服务器 |
| `max_header_fields` | 头部字段个数 | 双方 |
| `max_trailer_bytes` | trailer 字段行和最后的空行 | 双方 |
| `max_trailer_fields` | trailer 字段个数 | 双方 |
| `max_chunk_line_bytes` | 一个分块大小行，包括扩展和 CRLF | 双方 |
| `max_chunks` | 分块个数，包括结尾的零长度分块 | 双方 |
| `max_informational_responses` | 最终响应之前的 1xx 响应个数上限 | 客户端 |

超过 `max_body_bytes` 的 Content-Length 在分配内存或读取任何内容之前就会被拒绝。零不表示“不限”：限制为零就是不允许该资源，因此 `max_body_bytes = 0` 只允许空正文，`max_requests_per_connection = 0` 会不经服务就关闭每条连接。

### HTTP/1 如何使用 `request` 与 `response`

消息类型见 [HTTP 页面](../http/README.zh.md#类型)。HTTP/1 对它们应用以下规则。

**收到的消息。** `method` 和 `target` 保持线路上的拼写。`version` 为 `HTTP/1.0` 或 `HTTP/1.1`。`body` 保存去除分帧后的载荷，不保留分块边界和分块扩展。trailer 存放在 `trailers` 中，从不并入 `headers`。重复字段保持独立。收到的响应中，`content_type` 是第一个 `Content-Type` 的值（或为空），`headers` 中不含 `Content-Type` 字段，`chunked` 表示它是否以分块方式到达，`version` 是服务器的版本，`close` 表示连接是否在它之后结束。收到的响应可能包含 `Content-Length` 等受管字段；若要把这个值作为服务器响应转发出去，需先删除这些字段。

**写出的消息。** 字段名必须是 HTTP token，字段值不得包含 CR、LF、NUL 或除制表符以外的其他控制字符。`Content-Length`、`Transfer-Encoding`、`Connection` 和 `Trailer` 由 PACE 生成，不得出现在 `headers` 中。响应的 `Content-Type` 来自 `response::content_type`；服务器响应的 `headers` 中若有 `Content-Type` 字段，则由它取代（有多个时取第一个），因此恰好发送一个；值为空或状态码为 204 时不发送。除非 `headers` 中已有 `Date`（有多个时只发送第一个），服务器会为每个最终响应添加 `Date` 字段；101 和 CONNECT 的 2xx 响应头按原样发送。请求不得携带 `Expect` 或 `Upgrade`，也不会发送 `CONNECT`：这套 API 无法完成这些握手。HTTP/1.1 请求需要恰好一个合法的 `Host` 字段；一次性调用和 URL 客户端会自动添加。

- 请求的 `keep_alive` 生成 `Connection: keep-alive` 或 `Connection: close`。响应的 `close` 在该响应之后结束连接。
- `chunked = false` 时以 Content-Length 发送正文。`chunked = true` 时正文作为一个数据块发送（空正文则没有数据块），随后是结尾分块和 `trailers`。分块只改变分帧方式，正文仍是一整块缓冲区。
- trailer 需要 `chunked = true`。PACE 会校验它们，并写出列出其名字的 `Trailer` 字段。影响分帧、路由、连接控制、认证、Cookie 或内容处理的字段不能作为 trailer；`X-Checksum` 之类的普通字段可以。接收方同样拒绝被禁止的 trailer 以及 `Connection` 中点名的字段，即使它们没有被声明。
- 对 HTTP/1.0 请求，即使处理器要求 `chunked`，响应也使用 Content-Length；对 HTTP/1.0 请求返回带 trailer 的响应是无效的。
- 服务器总是写出 `HTTP/1.1` 状态行，常见状态码使用标准原因短语，其余使用 `Response`。

**HEAD 与无正文的状态码。** 对 `HEAD` 的应答携带正文本应具有的分帧字段（正文的 Content-Length，或设置了的 `representation_length`），但不带正文、分块和 trailer。204 和 304 没有正文或 Transfer-Encoding。304 可以用 Content-Length 携带所选表示的长度；205 带 `Content-Length: 0`，没有正文。客户端对 `HEAD`、204 和 304 不读取正文，它们声明的较大长度也不计入 `max_body_bytes`。客户端拒绝带有 Content-Length 或 Transfer-Encoding 的 204，以及正文非空的 205。

**信息性响应。** 持久连接客户端可将 `response_head_handler` 传给 `request(outgoing, callback)`。在最终响应之前，
每个 1xx 响应头都会调用该回调，总数受 `max_informational_responses` 限制。流式处理器可以通过
`body_writer::inform()` 发送最多八个信息性响应头。101 由 Upgrade 路径处理。

**Expect。** 对带有 `Expect: 100-continue` 的 HTTP/1.1 请求，服务器在开始读取尚未到达的正文时发送 `100 Continue`：缓冲式处理器运行之前，或流式处理器第一次通过 `body_reader` 读取时。被 `admit` 拒绝的请求，或流式处理器不读正文就应答的请求，直接得到最终响应而没有 `100 Continue`，随后连接关闭。该字段保留在 `request.headers` 中。HTTP/1.0 请求的 `100-continue` 被忽略，其他期望一律应答 417。

**Upgrade。** 带 `Upgrade` 字段的请求到达缓冲式处理器时，服务器按没有该字段处理，用 HTTP/1.1 应答（[RFC 9110 第 7.8 节](https://www.rfc-editor.org/rfc/rfc9110#section-7.8)）：对明文服务器执行 `curl --http2` 会得到 HTTP/1.1 响应。不提供到 HTTP/2 的升级（`Upgrade: h2c`）。只有流式处理器可以用 101 响应头切换协议；注册在 `GET` 路由上的 [`websocket::accept_handler`](../websocket/README.zh.md#扩展-connect) 就是切换到 WebSocket 的这样一个处理器。带 `Upgrade` 字段但不切换协议的响应（例如 426）也会在 `Connection` 中写出 `upgrade`（[RFC 9110 第 7.8 节](https://www.rfc-editor.org/rfc/rfc9110#section-7.8)）。凡是带 `Upgrade` 却没有切换协议的请求，无论由缓冲式还是流式处理器应答，响应都带 `Connection: close`，这样一遇到 Upgrade 请求就开始透传的前置代理身后不会再留下一个 HTTP 服务器。

## 函数

本模块的函数在各分页中说明：[`serve`、`serve_connection`](server.zh.md)；[`serve_proxy`](forward-proxy.zh.md)；[`async_get`、`async_fetch`、`async_post`、`get`、`post`、`fetch`](client.zh.md)；[`app`](app.zh.md)。

## 错误

双方都严格校验分帧。服务器以下表中的状态码应答错误输入并关闭连接；客户端抛出 `http::protocol_error` 并关闭连接。流式处理器通过 `body_reader::read()` 读取错误或超限的请求正文时，得到同样的异常。

`http::protocol_error` 派生自 `std::system_error`。对端超出大小或数量限制时（下表中 413 和 431 对应的情形），其错误码等于 `std::errc::message_size`，其余情况等于 `std::errc::protocol_error`。请先于 `std::system_error` 捕获它，后者同时涵盖传输错误。

| 输入 | 服务器应答 |
|:--|:--|
| 请求行、头部或分块语法错误；分块大小或 trailer 无效 | 400 |
| 重复的 Content-Length（即使值相同）、无效的 Content-Length | 400 |
| 同时有 Transfer-Encoding 和 Content-Length；重复的 Transfer-Encoding 字段 | 400 |
| `Connection` 点名 `Host`、分帧字段或 `Trailer` | 400 |
| HTTP/1.1 请求没有 `Host`；任何请求带两行 `Host`，或 `Host` 为空或无效（不是 `uri-host[:port]`，或含逗号） | 400 |
| 带 Transfer-Encoding 的 HTTP/1.0 请求 | 400 |
| 输入结束时消息不完整 | 仍能应答时为 400 |
| 单个 `chunked` 以外的传输编码 | 501 |
| 缓冲式处理器收到 `CONNECT` 请求 | 501 |
| `100-continue` 以外的 `Expect` 字段 | 417 |
| 正文或分块个数超限 | 413 |
| 头部、trailer 或分块行的字节数或字段数超限 | 431 |
| `HTTP/1.0`、`HTTP/1.1` 以外的版本 | 505 |

分块扩展会被校验（token 或带引号字符串形式的值），然后忽略。`Host` 只做语法检查（RFC 9112 第 3.2 节；HTTP/1.0 请求可以不带）；虚拟主机、认证和来源策略由应用负责。其他错误（应用输入无效、传输错误、取消）见[服务器](server.zh.md#错误)和[客户端](client.zh.md#错误)页面。

## 线程与并发

本模块的每个对象都绑定到运行它的 context，所有操作都在该 context 的线程上执行。服务器依次处理同一连接上的请求；不同连接并发运行，服务器跑在多个 worker 上时会分布在不同线程上，并共享处理器的状态。客户端同一时刻只允许一次交换。细节见[服务器](server.zh.md#线程与并发)和[客户端](client.zh.md#线程与并发)页面。

## 生命周期与所有权

消息是拥有数据的值。服务器拥有每条已接受的连接及其处理器副本；客户端拥有自己的传输。监听器、context 和 TLS 配置是借用的，必须比使用它们的 task 活得更久。具体规则见各页面。

支持 NEON 的 arm64 构建使用 NEON 扫描字段值和行分隔符；以 SSE4.2 为目标的 x86-64 构建使用 SSE4.2。
其他构建使用标量实现。解析器直接读取接收缓冲区中的头部，并把解析出的字段存入消息。各路径使用相同的 HTTP/1 字段语法和限制。

## 限制与默认值

| `limits` 成员 | 默认值 |
|:--|:--|
| `max_header_bytes` | 16 KiB |
| `max_body_bytes` | 1 MiB |
| `max_requests_per_connection` | 1000 |
| `max_header_fields` | 100 |
| `max_trailer_bytes` | 8 KiB |
| `max_trailer_fields` | 32 |
| `max_chunk_line_bytes` | 1024 字节 |
| `max_chunks` | 65536 |
| `max_informational_responses` | 8 |
| 服务器状态码范围 | 200–599 |

服务器和客户端选项各有默认值，见[服务器](server.zh.md#限制与默认值)和[客户端](client.zh.md#限制与默认值)页面。

## 参见

- [HTTP 消息](../http/README.zh.md)、[路由](../http/router.zh.md)、[跨协议的 URL 客户端](../http/clients.zh.md)
- [正向代理服务器](forward-proxy.zh.md)、[网关服务](../gateway/README.zh.md)
- [TLS](../tls/README.zh.md)、[TCP](../net/tcp.zh.md)
- 教程：[HTTP 客户端](../../tutorial/02-http-client.zh.md)、[HTTP 服务器](../../tutorial/03-http-server.zh.md)；指南：[HTTP 实用做法](../../guides/http-recipes.zh.md)
- [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html)，HTTP/1.1 消息语法
