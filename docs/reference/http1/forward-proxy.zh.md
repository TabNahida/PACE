<!-- source-hash: f6d8a4da1972 -->
# HTTP/1 正向代理服务器

[English](forward-proxy.md) · [HTTP/1](README.zh.md)

## 概述

`serve_proxy` 是 HTTP 正向代理的入站一半：它用 [HTTP/1 服务器](server.zh.md)读取客户端的请求并完成认证，然后把每个会话作为
`proxy_request` 交给应用，自己不连接任何地方。应用的路由根据目标、用户和请求选择出站（直连、[代理链](../proxy/README.zh.md)、隧道、拦截页），
并转发会话的字节。它覆盖两种代理请求：

- **CONNECT** `host:port`：客户端发送的目标原样给出；2xx 应答之后，客户端连接就是一条字节流。代理可以在调用处理器之前发送 200，
  也可以把应答留给处理器，这样出站失败时处理器能报告 502 或 504。
- **转发**（`GET http://host[:port]/path HTTP/1.1`）：目标取自绝对形式的请求目标；请求头改写为发往源站的形式（origin 形式、Host
  在最前、去掉逐跳字段、`Connection: close`）；还有一条流，恰好把这一个请求送到源站、把它的应答送回，并对客户端标明
  `Connection: close`。会话就是普通字节，因此任何出站都适用。

会话的连接是自有的（[`http::tunnel_ownership::owned`](../http/README.zh.md#tunnel_ownership)）：它比处理器活得更久，
所以路由可以在独立的 task 中启动转发后直接返回。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http1/forward_proxy.hpp>`，由 `<pace/http1.hpp>` 包含 | `http1`（默认开启）；`tls::stream` 重载需要 `tls = true` |

只服务 HTTP/1：浏览器和命令行工具与代理之间说的是 HTTP/1.1。每条连接最多交出一个会话；代理自己应答的请求（400、407）在没有正文时保留连接，
客户端可以在同一连接上带凭据重试。一个转发会话只承载一个请求：`into_stream()` 的流从不把客户端随后的请求交给源站，并且无论源站怎么说，都把它的应答标为
`Connection: close`，因此保持连接的客户端不会把该源站后来的应答当成另一主机的应答。

## 概要

```cpp
#include <pace/http1.hpp>
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <exception>
#include <utility>

// Relays one session: the client's bytes (the forwarded head first) to the origin, and the answer back.
pace::task<void> relay_session(pace::any_stream client, pace::tcp::stream upstream)
{
    try
    {
        (void)co_await pace::relay(client, upstream);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed session ends only itself
    {
    }
}

// The application's router. Here every session goes out directly.
pace::task<void> route(pace::http1::proxy_request session)
{
    auto upstream = co_await pace::tcp::connect(pace::as_result, session.target.host, session.target.port);
    if (!upstream)
    {
        // Deferred CONNECT answers and forward requests can both be answered by the proxy itself.
        auto failed = pace::http::text("upstream unreachable\n", 502);
        co_await session.answer(std::move(failed));
        co_return;
    }
    if (session.type == pace::http1::proxy_request::kind::connect)
    {
        co_await session.answer({.status = 200});
    }
    // The session owns its connection: relay it in a task of its own and return.
    auto& io = session.context();
    io.spawn(relay_session(session.into_stream(), std::move(upstream).value()));
}

pace::task<void> serve_client(pace::tcp::stream client, const pace::http1::proxy_server_options& options)
{
    try
    {
        co_await pace::http1::serve_proxy(std::move(client), route, options);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed connection ends only itself
    {
    }
}

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 3128});
            pace::http1::proxy_server_options options;
            options.defer_connect_answer = true;
            options.verify = [](const pace::http1::proxy_login& login)
            { return login.credentials.matches("user", "secret"); };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (;;)
                    {
                        (void)group.spawn(serve_client(co_await listener.accept(), options));
                    }
                }
            );
        }
    );
}
```

## 类型

### `proxy_server_options`

| 成员 | 含义 |
|:--|:--|
| `server` | 请求头的 [`server_options`](server.zh.md#server_options)：`bounds`（`max_header_bytes`、`max_header_fields` 等）、`header_timeout`、`request_timeout`、`send_timeout`，以及在代理自身检查之前运行的 `admit`。会话交出后它们不再生效 |
| `verify` | `proxy_account_check`。设置后，每个请求都需要一个它接受的 Basic `Proxy-Authorization` 字段；其他请求得到 407 和 `Proxy-Authenticate: Basic realm="<realm>"`。为空：不认证 |
| `realm` | 407 质询的 realm，默认 `"proxy"`：不含 `"` 和 `\` 的可打印 ASCII |
| `defer_connect_answer` | 仅用于 CONNECT。`false`（默认）：处理器运行前发送 200。`true`：什么都不发送，由处理器用 `proxy_request::answer` 应答 |
| `forward_origin_form` | 把 origin 形式和星号形式的请求（带 Host 的 `GET /path`、`OPTIONS *`）转发到其 Host 字段的 authority。`false`（默认）：它们不是代理请求，应答 400 |
| `forward_https` | 转发绝对形式的 `https://` 请求，目标端口默认 443；应用需要自己通过 TLS 连接源站。`false`（默认）：应答 400 |

无效选项（无效的 realm、空处理器、无效的 `server` 超时）在读取任何数据之前由 task 抛出 `std::invalid_argument`。

### `proxy_account_check` 与 `proxy_login`

`proxy_account_check` 保存任意可调用对象，它接受 `const proxy_login&`，返回 `bool` 或 `pace::task<bool>`：查表可以立即回答，
查数据库可以是协程。返回 true 表示接受凭据，用户名成为 `proxy_request::user`。副本共享同一个可调用对象；空检查转换为 `false`。
只有格式正确的 Basic 字段才会交给检查（用 [`http::parse_basic_authorization`](../http/README.zh.md#basic_credentials-parse_basic_authorization-basic_authorization) 解析）；
缺失、格式错误或非 Basic 的字段直接得到 407。用 `login.credentials.matches(user, password)` 比较密码，它以常数时间运行。
检查在读完请求头之后运行，不受 `request_timeout` 约束。

| `proxy_login` 成员 | 含义 |
|:--|:--|
| `credentials` | `http::basic_credentials`：用户名和密码 |
| `connection` | `std::shared_ptr<const http::connection_info>`：客户端的对端与本地地址，以及受信任的 PROXY 头 |

### `proxy_request`

| 成员 | 含义 |
|:--|:--|
| `type` | `proxy_request::kind::connect` 或 `proxy_request::kind::forward` |
| `target` | `proxy_target`：客户端发送的目标，`host`（名字或 IP 字面量；IPv6 不带方括号）和 `port`。转发请求的端口按 scheme 取默认值（80，`https://` 为 443），origin 形式请求的端口按连接取默认值（80，TLS 上为 443）。它的字段与 `proxy::address` 相同：`proxy::address{target.host, target.port}` |
| `user` | 账户检查接受的用户名；没有 `verify` 时为空 |
| `forwarded_head` | 仅用于转发：发往源站的请求头；CONNECT 时为空。见下文 |
| `head` | `http::request`：收到的请求头，不含正文：`method`、`version`、头字段（包括 `Proxy-Authorization`；记录日志前请去掉它）、`form`、`target_scheme`、`target_authority`，以及带客户端地址的 `connection`。仅供参考：代理接管连接时，会话已从请求中取得其分帧信息（方法、版本、`Content-Length`、chunked 编码、升级），所以修改 `head` 不会改变任何行为 |

`proxy_request` 只能移动，拥有客户端连接，该连接位于运行 `serve_proxy` 的 context 上。连接本身是私有的：只能通过 `answer()` 和
`into_stream()` 使用它，因此不会误把转发会话不分帧地转发出去。

`forwarded_head` 依次是 `METHOD origin形式目标 VERSION`、`Host`（按收到的样子给出目标的 authority），然后是按收到顺序排列的其他字段，
去掉逐跳字段：`Connection` 及其点名的所有字段、`Keep-Alive`、`Proxy-Connection`、`Proxy-Authorization`、`Proxy-Authenticate`、`TE`，
以及 `Connection` 未点名 `upgrade` 时的 `Upgrade`。`Content-Length`、`Transfer-Encoding`、`Trailer` 和 `Expect` 保留，因为正文会按客户端的分帧
原样跟在后面。请求头以 `Connection: close` 结尾，升级请求（经代理的 WebSocket）则以 `Connection: Upgrade` 结尾，之后两个方向都承载升级后的协议。
版本沿用客户端的版本，因此 HTTP/1.0 客户端得到的应答它能读懂。应用可以在 `into_stream()` 之前编辑 `forwarded_head`，例如加上 `Via` 或
`X-Forwarded-For`，但要保留请求行和分帧字段；PACE 两者都不添加，`Max-Forwards` 按收到的样子保留。

| 成员函数 | 含义 |
|:--|:--|
| `bool answered() const noexcept` | 客户端是否已经得到代理的应答：CONNECT 的 2xx，或任何一次 `answer()` |
| `bool is_open() const noexcept` | 会话是否仍持有打开的连接：`into_stream()` 之后，或 `answer()` 结束会话之后为 false |
| `io_context& context() const noexcept` | 连接所在的 context，即运行 `serve_proxy` 的 context：在那里运行会话 |
| `task<void> answer(http::response reply)` | 代理自己的应答。对 CONNECT，2xx（无正文）打开隧道。其他最终状态，以及转发请求上的任何状态（502、拦截页），都是带 `Content-Length`（204 和 304 没有）和 `Connection: close` 的完整响应，HEAD 请求不带正文。随后连接先半关闭，再最多排空 100 ms 和 64 KiB，以免在客户端读到应答之前因关闭而被重置，最后关闭。`reply.headers` 中没有 Content-Type 且该状态有正文时发送 `reply.content_type` |
| `any_stream into_stream(http1::limits bounds = {})` | 要转发给出站的会话字节流，见下文。会取走连接和 `forwarded_head` |

`answered()` 为 true、连接已被取走或关闭时，`answer()` 抛出 `std::logic_error`；状态不在 200 到 599 之间、使用 chunked 编码或 trailer、
2xx CONNECT、204 或 304 应答带正文、含分帧字段（`Content-Length`、`Transfer-Encoding`、`Connection`、`Trailer`）或字段无效时抛出
`std::invalid_argument`。对尚未应答的延迟 CONNECT，以及连接已被取走或关闭时，`into_stream()` 抛出 `std::logic_error`。

CONNECT 的流就是隧道本身，在 `pace::relay` 中保留 Linux splice。转发会话的流把会话限定为一次交换：

- 读取（客户端到源站）先交付 `forwarded_head`，再恰好交付请求正文（按 `Content-Length` 或 chunked 分帧），然后在客户端关闭时给出流结束。
  chunked 分帧在通过时检查：分块大小行（十六进制数字，之后只允许以 `;` 分隔、由 token 和带引号字符串组成的扩展，受
  `bounds.max_chunk_line_bytes` 约束）、CRLF，以及按服务器字段语法检查的 trailer 字段（不允许 obs-fold，受 `max_trailer_bytes` 和
  `max_trailer_fields` 约束）。客户端在请求之后发送的内容，
  例如带着 Cookie 和 `Proxy-Authorization` 的流水线请求，会被丢弃，永远到不了源站；超过 64 KiB 则结束会话。
- 写入（源站到客户端）接收源站的应答。每个响应头都按服务器的字段语法解析，并只用检查过的部分重建：状态行写成 `HTTP/1.1`、状态码，
  以及只含 HTAB、SP、VCHAR 和 obs-text 的原因短语，字段每行一个。这些头受 `bounds.max_header_bytes`、`max_header_fields` 和
  `max_informational_responses` 约束。中间的 1xx 头（`100 Continue`）会通过，但不发给 HTTP/1.0 客户端。最终响应头去掉 `Connection`、
  它点名的字段、`Keep-Alive`、`Proxy-Connection`、`Upgrade`、`Proxy-Authenticate` 和 `Proxy-Authentication-Info`（源站不能向客户端索要代理凭据），
  存在 `Transfer-Encoding` 时还去掉 `Content-Length`（RFC 9112 第 6.3 节），并加上 `Connection: close`。
- 应答正文按其分帧原样通过：HEAD 请求、204 和 304 没有正文；按 `Content-Length` 的字节数；按上述方式检查的 chunked 分帧；否则直到源站关闭。
  正文之后客户端一侧被半关闭，源站随后发送的任何内容都被丢弃，因此客户端是否遵守 `Connection: close` 不再是该源站与客户端下一个请求之间唯一的屏障。
- 升级请求（经代理的 WebSocket）只有在源站的 `101` 原样交给客户端之后，才打开请求之后的客户端到源站方向；其他应答按上述方式处理。
- 请求正文或源站响应头格式错误，或源站在最终响应头完整之前结束，都会关闭连接，并以 `http::protocol_error` 使该操作失败。此时客户端得不到应答；
  想改发 502 的路由要自己读取源站的响应头。
- Linux splice 只用于字节原样通过且无需计数的地方：以源站关闭结束的源站到客户端正文，以及已切换协议的升级的两个方向。

### `proxy_handler`

`std::function<pace::task<void>(proxy_request)>`：接收每个会话。

## 函数

### `serve_proxy`

```cpp
pace::task<void> serve_proxy(pace::tcp::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options = {});
pace::task<void> serve_proxy(pace::tcp::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options, std::span<const std::byte> pre_read);
pace::task<void> serve_proxy(pace::tls::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options = {}); // tls = true
```

在一条连接上服务代理请求。每个请求头由 HTTP/1 服务器在 `options.server` 的约束内读取并校验。然后：

1. 对目标分类：CONNECT、绝对形式的 `http://` 目标，或（选择开启后）`https://` 目标与 origin 形式目标。其他情况得到 400。
2. 设置了 `verify` 时检查凭据；失败得到 407。
3. 接管连接（CONNECT：除非延迟应答，否则先发送 200），服务器放手，然后用 `proxy_request` 运行 `handle`。

`handle` 返回时调用返回；连接先结束时（客户端关闭，或空闲超过 `header_timeout`）不调用 `handle` 直接返回。`pre_read` 重载先重放已经从连接读出的字节，
例如混合 SOCKS 与 HTTP 端口窥探的那个字节，或 [`proxy::server_options::handoff`](../proxy/README.zh.md) 交出的前缀；它在返回前复制这些字节。
TLS 重载在握手之后服务通过 `https://` 访问的代理（ALPN 为 `http/1.1` 或无）。

## 错误

| 情况 | 结果 |
|:--|:--|
| 请求头格式错误、超出限制、不支持的分帧 | HTTP/1 服务器的应答（400、413、417、431、501、505），然后关闭连接 |
| 未设置 `forward_origin_form` 时的 origin 形式或星号形式请求 | 400；请求没有正文时保留连接 |
| 未设置 `forward_https` 时的 `https://` 目标 | 400，同上 |
| 设置 `verify` 时 `Proxy-Authorization` 缺失、格式错误或被拒绝 | 407 和 `Proxy-Authenticate`，同上 |
| 账户检查抛出异常 | 500，然后关闭连接；`std::system_error` 则从 task 传播 |
| 请求头发到一半超过 `header_timeout` | task 抛出带 `std::errc::timed_out` 的 `std::system_error` |
| 传输错误、取消、`handle` 抛出的异常 | 从 task 传播 |
| 无效选项或空处理器 | task 抛出 `std::invalid_argument` |

安全提示：`target.host` 是客户端写下的名字，未经规范化（大小写、末尾的点、IP 字面量的各种写法），所以目标规则要作用于解析后的地址，而不是这个字符串。
账户检查本身没有限速或锁定。记录 `head` 的日志时去掉 `Proxy-Authorization`。

## 线程与并发

`serve_proxy` 和 `handle` 在客户端流的 context 上运行，会话的连接也位于该 context。用 `session.context().spawn(…)`
或该 context 上的 task 组启动转发。账户检查也在那里运行；`proxy_server_options` 的副本共享它的可调用对象，因此被多个 context 上的连接共享的检查要自行同步其状态。

## 生命周期与所有权

`serve_proxy` 在交出会话之前拥有客户端流；之后会话拥有连接以及服务器在请求头之后已读入的字节（包括流水线请求的字节），直到 `into_stream()` 取走它们。销毁 `proxy_request` 或它的流会关闭连接。
在 TLS 上，丢弃会话前先调用 `shutdown_write()`，否则客户端收不到 `close_notify`。交出的会话不再受服务器超时约束：用 `relay_options` 或路由自己的期限约束它。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| 请求头限制与超时 | 与 [`server_options`](server.zh.md#限制与默认值) 相同 |
| 每条连接的会话数 | 1 |
| CONNECT 应答 | `HTTP/1.1 200 Connection Established`，在处理器运行前发送 |
| `realm` | `"proxy"` |
| origin 形式与 `https://` 目标 | 以 400 拒绝 |
| 转发的 `Connection` | `close`，升级时为 `Upgrade` |
| `into_stream()` 中的源站响应头 | `limits{}`：16 KiB、100 个字段、8 个中间应答 |
| 转发请求之后丢弃的客户端字节 | 64 KiB，之后结束会话 |
| `answer()` 之后的排空 | 100 ms 或 64 KiB |

## 参见

- [HTTP/1 服务器](server.zh.md)、[HTTP/1](README.zh.md)、[HTTP 类型与隧道](../http/README.zh.md)
- [代理客户端与 SOCKS5 服务器](../proxy/README.zh.md)、[TCP](../net/tcp.zh.md)
