<!-- source-hash: b279104b7b0a -->
# WebTransport

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::webtransport` 实现基于 HTTP/3 的 WebTransport
（[draft-ietf-webtrans-http3-17](https://datatracker.ietf.org/doc/draft-ietf-webtrans-http3/)）：会话由
`:protocol` 为 `webtransport-h3` 的扩展 CONNECT（[RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)）建立，双方都可以
在会话中打开双向流和单向流，并交换不可靠的数据报（[RFC 9297](https://www.rfc-editor.org/rfc/rfc9297) HTTP Datagram，
承载在 QUIC DATAGRAM 帧中）。服务端在 HTTP/3 服务器的路由上接受会话，客户端连接一个 `https://` URL。

| 头文件 | 包 config |
|:--|:--|
| `<pace/webtransport.hpp>`（内容在 `<pace/webtransport/session.hpp>`） | `webtransport`（默认开启），在 `http3 = true` 时构建 |

本模块定义 `PACE_HAS_WEBTRANSPORT`，库为 `pace_webtransport`，C++ 命名模块为 `pace.webtransport`。构建选项
`--webtransport=n` 不构建本模块，此时 HTTP/3 既不提供也不识别 WebTransport。

实现的是 draft 17。draft 15、16 的线上格式与之相同，只有 `SETTINGS_WT_ENABLED` 的码点不同，因此 PACE 同时发送和接受这两个
码点（draft 17 第 7.1 节），并接受旧客户端使用的 `:protocol` 值 `webtransport`。基于 HTTP/2 的 WebTransport 没有实现，
见[未实现的部分](#未实现的部分)。

## 概要

```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

// Echo every bidirectional stream and every datagram of a session until the client closes it.
pace::task<void> echo(pace::webtransport::session& session)
{
    for (;;)
    {
        auto stream = co_await session.accept_stream(); // throws once the session has ended
        std::array<std::byte, 4096> buffer{};
        while (const auto count = co_await stream.read_some(buffer))
        {
            co_await stream.write_all(std::span(buffer).first(count));
        }
        stream.finish_write();
    }
}

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 4433}, security);
    pace::http::router routes;
    routes.add("CONNECT", "/echo", pace::webtransport::accept_handler(echo, {.protocols = {"echo/1"}}));
    pace::http3::server_options options;
    options.webtransport = true; // advertise SETTINGS_WT_ENABLED
    co_await pace::http3::serve(listener, routes, options);
}

pace::task<void> client()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    auto session = co_await pace::webtransport::connect(
        "https://localhost:4433/echo",
        {.tls = &trust, .protocols = {"echo/1"}}
    );
    auto stream = co_await session.open_stream();
    co_await stream.write_all(pace::as_bytes("hello"));
    stream.finish_write();
    (void)co_await session.send_datagram(pace::as_bytes("ping"));
    co_await session.close(0, "done"); // WT_CLOSE_SESSION, then the connection closes
    (void)co_await session.closed();
}

int main()
{
    pace::run(serve);
}
```

## 服务端

当 `http3::server_options::webtransport` 为真时，HTTP/3 服务器提供 WebTransport（在 `http::app` 上设置
`http3_listen_options::server` 中的这个字段）。此时它在 `SETTINGS_ENABLE_CONNECT_PROTOCOL` 之外发送 `SETTINGS_WT_ENABLED`
（两个码点）和 `SETTINGS_H3_DATAGRAM`；识别客户端打开的 WebTransport 流；在客户端的 SETTINGS 到达之前暂不处理 WebTransport
请求（第 3.1 节），最多等待 `request_timeout`。没有协商 QUIC DATAGRAM 帧的连接不提供 WebTransport。

`accept_handler(handle, options)` 返回用于 `CONNECT` 路由的 `http::handler`；`handle` 是 `session_handler`，即
`std::function<task<void>(session&)>`。对每个请求，它依次检查：

| 检查 | 失败时 |
|:--|:--|
| HTTP/3 | 501（HTTP/1.1 和 HTTP/2） |
| `:protocol` 为 `webtransport-h3`（或 `webtransport`）的扩展 CONNECT，没有内容 | 400 |
| 服务器提供 WebTransport（`server_options::webtransport`） | 501 |
| 客户端启用了 HTTP Datagram（`SETTINGS_H3_DATAGRAM`） | 400 |
| 客户端发送了 `reset_stream_at` 传输参数（缺少它时其会话是格式错误的，第 3.1 节） | 400 |
| 有 `Origin` 时：`check_origin`，默认要求 `https://` 加请求自身的 authority | 403 |
| 设置了 `authorize` 时由它决定 | 403 |
| 该处理器及其所有副本中运行的会话少于 `max_sessions` | 429 |

随后它从客户端 `WT-Available-Protocols` 提供的协议中选出 `options.protocols` 里排在最前的一个，放在 `WT-Protocol` 中返回，
回答 200 并运行 `handle(session)`。`handle` 返回时，如果会话仍然打开，服务端以代码 0 关闭它，并最多等待 `close_timeout`
让客户端结束它那一侧的 CONNECT 流。`handle` 抛出异常时会话被重置。

| `server_options` 字段 | 默认值 | 含义 |
|:--|:--|:--|
| `protocols` | 空 | 按优先顺序排列的应用协议；可打印 ASCII |
| `authorize` | 空（允许） | `bool(const http::request&)`，在 Origin 检查之后调用 |
| `check_origin` | 空（同源） | `bool(std::string_view origin, const http::request&)` |
| `max_sessions` | 256 | 该处理器及其副本的并发会话数 |
| `close_timeout` | 1 秒 | 关闭后等待客户端结束 CONNECT 流的时间 |

没有 WebTransport 流量控制（见[未实现的部分](#未实现的部分)）时，一条连接同一时间只承载一个会话（draft 17 第 4.1 节）：同一连接上
的第二个 WebTransport CONNECT 以 `H3_REQUEST_REJECTED` 拒绝。连接上的其他请求照常处理。服务器的优雅关闭（GOAWAY，连接达到
`max_requests_per_connection` 时也会发送）不会结束正在运行的会话，会话仍可打开流；`session::draining()` 会报告这一点，以便应用关闭会话。

## 会话

`session` 在其处理器运行期间（服务端）或被销毁之前（客户端）有效。所有调用都在连接所属的 context 上运行。

| 成员 | 含义 |
|:--|:--|
| `accept_stream()` | 对端打开的下一条流，双向或单向 |
| `open_stream(quic::stream_type)` | 新的流；对端的 QUIC 流数上限已满时等待 |
| `send_datagram(bytes)` | 已排队时返回 `true`；QUIC 发送队列已满时返回 `false` |
| `receive_datagram()` | 下一个数据报，会话结束后为空 |
| `max_datagram_size()`、`dropped_datagrams()` | 当前的载荷上限；因已有 16 个在等待而丢弃的接收数据报数 |
| `close(code, message)` | `WT_CLOSE_SESSION`、CONNECT 流的 FIN、重置所有流 |
| `drain()`、`draining()` | 发送 `WT_DRAIN_SESSION`；对端是否发送了它，或其连接是否即将结束 |
| `closed()` | 等待会话结束，返回 `close_info{code, message, clean}` |
| `is_open()`、`protocol()`、`request()`、`id()`、`context()` | 状态、协商出的协议、CONNECT 请求、会话 ID |

任一方发送 `WT_CLOSE_SESSION`（消息在字符边界处截断到 1024 字节）、CONNECT 流结束（代码 0、消息为空）或被重置、或连接结束
（`clean` 为假）时，会话结束。此后会话的流以 `WT_SESSION_GONE` 重置，`accept_stream()`、`open_stream()` 和
`send_datagram()` 抛出 `std::system_error(connection_aborted)`。对端在 `WT_CLOSE_SESSION` 之后在 CONNECT 流上发送的任何内容、
格式错误的 `WT_CLOSE_SESSION`，以及只属于 HTTP/2 的 `WT_MAX_STREAM_DATA`、`WT_STREAM_DATA_BLOCKED` 胶囊，都会以
`H3_MESSAGE_ERROR` 重置 CONNECT 流。CONNECT 流上的 `STOP_SENDING` 同样结束会话：本端停止向其写入，并最多等待 `close_timeout`（客户端为 1 秒），让对端可能先发出的
`WT_CLOSE_SESSION` 或 FIN 给出原因；否则会话以 `clean` 为假结束，CONNECT 流被重置。在客户端，`closed()` 还会等待会话所在的连接关闭。

## 流

`webtransport::stream` 是没有 HTTP 帧的 QUIC 流，操作与 `quic::stream` 相同：`read_some`、`write_all`、`finish_write` /
`shutdown_write`、`reset(code)`、`stop_sending(code)`、`close()`、`peer_reset()`、`peer_stop()`、`id()`、
`is_unidirectional()`、`is_local()`。它满足 `byte_stream`。应用错误码为 32 位；PACE 把它们映射到 HTTP/3 的
`WT_APPLICATION_ERROR` 区间（跳过保留码点 `0x1f * N + 0x21`）并反向映射，区间之外的代码使 `peer_reset()` 为空。销毁未结束的流
会以代码 0 重置它；`finish_write()` 之后，已写的数据仍会送达对端。

`reset(code)` 按第 4.4 节的要求发送 RESET_STREAM_AT（draft-ietf-quic-reliable-stream-reset），其 Reliable Size 覆盖流头：即使
流头丢失后重传，对端也总能知道该流属于哪个会话，而流头之后写入的数据可能被丢弃。收到的重置若恰好在流头之后结束流，读取时报告为
重置而不是流结束。会话要求对端提供 `reset_stream_at` 传输参数，PACE 的 QUIC 总是发送它；万一缺少，重置会等到流头被确认后再发送
RESET_STREAM。

对端打开的流最多 64 条等待 `accept_stream()`，更多的以 `WT_BUFFERED_STREAM_REJECTED` 重置。在其会话的 CONNECT 之前到达的
流会被缓冲（每条连接 16 条，最多 5 秒），超出部分以 `WT_BUFFERED_STREAM_REJECTED` 重置；属于已结束会话的流，或会话 ID 超出客户端
QUIC 流数上限的流，以 `WT_SESSION_GONE` 重置。
会话 ID 不是客户端发起的双向流时，以 `H3_ID_ERROR` 关闭连接。

## 客户端

`connect(io, url, options)`（以及在当前 context 上运行的 `connect(url, options)`）以 ALPN `h3` 打开到 `https://` URL 的新
QUIC 连接，等待服务器的 SETTINGS 后发送 CONNECT。启用 DNS 后，域名 URL 与 [HTTP/3](../http3/README.zh.md) 一样，在 IPv6 和 IPv4 地址之间竞速 QUIC 握手。数字地址跳过 DNS。

`connect(transport, authority, target, options)` 使用已建立、协商了 `h3` 和 DATAGRAM 帧的 QUIC 连接。两种方式下会话都拥有该连接，并在结束时关闭它。

| `client_options` 字段 | 含义 |
|:--|:--|
| `tls` | 信任与客户端身份，借用；ALPN 设为 `h3`。为空时使用系统信任 |
| `transport` | QUIC 设置，借用；必须保持启用 DATAGRAM 帧 |
| `bounds` | 连接的 `http3::limits` |
| `protocols` | 放在 `WT-Available-Protocols` 中提供；`WT-Protocol` 不在此列表中时调用失败 |
| `headers` | 额外的请求字段，例如 `Origin` 或 `Authorization` |

服务器没有发送 `SETTINGS_WT_ENABLED`、`SETTINGS_H3_DATAGRAM` 或 `reset_stream_at` 传输参数时，调用以
`http::protocol_error` 失败；状态码不是 2xx 时，
以消息中包含该状态码的 `std::system_error(permission_denied)` 失败。

## 未实现的部分

| 功能 | 原因 |
|:--|:--|
| 基于 HTTP/2 的 WebTransport（[draft-ietf-webtrans-http2](https://datatracker.ietf.org/doc/draft-ietf-webtrans-http2/)） | 它在一条 HTTP/2 流内以 `WT_STREAM` 胶囊复用多条流，自带强制的逐流和会话级流量控制（`WT_MAX_STREAM_DATA`、`WT_MAX_DATA`、`WT_MAX_STREAMS`）与重置：这是与 QUIC 并列的第二套流传输，不是现有扩展 CONNECT 和胶囊支持的延伸。以后的版本可以在同样的 `session` 和 `stream` 类型之下加入它。 |
| WebTransport 流量控制和每条连接多个会话 | 只有连接池化才需要（draft 17 第 5 节）；PACE 不发送 `SETTINGS_WT_INITIAL_*`，所以流量控制保持关闭、相关胶囊被忽略，一条连接只承载一个会话。 |
| 会话被接受之前缓冲数据报 | draft 17 为 SHOULD；PACE 丢弃它们，这是 RFC 9297 对任何数据报都允许的。 |

## 互通

`tests/interop/webtransport_peers.py` 在 PACE 与实现 draft 16 的 [webtransport-go](https://github.com/quic-go/webtransport-go)
v0.14.0 之间运行一个会话（协议协商、两个方向上的两种流、数据报、使用 RESET_STREAM_AT 的流重置、关闭代码和消息），PACE 分别作为
客户端和服务端。
