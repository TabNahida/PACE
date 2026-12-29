<!-- source-hash: 5455fb77fa34 -->
# HTTP/1 客户端

[English](client.md) · [HTTP/1](README.zh.md)

## 概述

发送 HTTP/1 请求有三种方式：持久连接 `connection`（TLS 上为 `secure_connection`，在你持有的任意流上为 `basic_connection<any_stream>`），在你打开的连接上依次发送请求；向数字端点发起的一次性调用；以及 URL 调用，可以在协程中使用（`async_get`、`async_post`、`async_fetch`），也可以作为直接阻塞调用（`get`、`post`、`fetch`）。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http1.hpp>` | `http1`（默认开启）；`secure_connection`、`https://` 和 `tls::config` 重载需要 `tls = true`；URL 中的主机名需要 `dns = true`；`client_options::proxy` 需要 `proxy = true` |

默认情况下，响应在[限制](README.zh.md#limits)范围内完整缓冲；4xx 或 5xx 状态是正常响应。任何调用都不跟随重定向、不重试、不保存 Cookie、不解压；只有一次性调用和 URL 调用会在设置了 `client_options::proxy` 时走代理。URL 调用遵循 [HTTP/1、HTTP/2 和 HTTP/3 共同的规则](../http/clients.zh.md)。构建包含 HTTP/2 时，直连的 `https://` URL 调用会在 ALPN 中同时提供 `h2` 和 `http/1.1`，服务器选择 `h2` 时改用 HTTP/2 应答；将 `client_options::allow_http2` 设为 false 可让它们保持 HTTP/1。持久连接始终使用 HTTP/1。本页所有名字都在 `pace::http1` 中；`pace::http` 里不带版本前缀的 `http::get` 等 URL 调用属于[统一客户端](../http/clients.zh.md)，不接受限制参数。

持久连接复用一个最多 8 KiB 的缓冲区来解析响应头。在 POSIX TCP 上，客户端可以一起提交定长请求的头部和正文，省去将正文复制到编码缓冲区的开销。

## 概要

```cpp
#include <pace/http1.hpp>

#include <iostream>

pace::task<void> two_requests(pace::io_context& io, pace::tcp::endpoint server)
{
    // A persistent connection: requests are sent one after another.
    pace::http1::connection client(co_await pace::tcp::connect(server, {.context = &io}));
    for (const char* target : {"/a", "/b"})
    {
        auto reply = co_await client.request({.method = "GET", .target = target, .headers = {{"Host", "localhost"}}});
        std::cout << target << ": " << reply.status << '\n';
    }

    // One-shot calls open and close their own connection.
    auto health = co_await pace::http1::async_get(io, server, "/health");
    auto posted = co_await pace::http1::async_post(io, "http://127.0.0.1:8080/items", R"({"id":1})", "application/json");
    std::cout << health.status << ' ' << posted.status << '\n';
}

int main()
{
    // A direct call blocks this thread and needs no running context.
    auto reply = pace::http1::get("http://127.0.0.1:8080/health");
    std::cout << reply.body;
}
```

## 类型

### `basic_connection`, `connection`, `secure_connection`

```cpp
template <class Transport>
class basic_connection
{
public:
    explicit basic_connection(Transport stream, limits bounds = {}, client_options options = {});
    basic_connection(basic_connection&&) noexcept = default;
    basic_connection& operator=(basic_connection&&) noexcept = default;
    basic_connection(const basic_connection&) = delete;
    basic_connection& operator=(const basic_connection&) = delete;
    ~basic_connection() = default;

    task<http::response> request(http::request outgoing);
    task<http::response> request(http::request outgoing, http::response_head_handler informational);
    template <std::same_as<http::request_stream> Stream = http::request_stream>
    task<http::response> request(http::request outgoing, Stream body);

    [[nodiscard]] Transport& transport() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    void close() noexcept;
};

using connection = basic_connection<tcp::stream>;
using secure_connection = basic_connection<tls::stream>;  // with PACE_HAS_TLS
// Also instantiated: basic_connection<pace::any_stream>, and basic_connection<proxy::stream> with PACE_HAS_PROXY.
```

一条持久的 HTTP/1 连接：同一时刻一次交换，运行在流所属的 context 上。只提供上面这些实例化；其他任意字节流通过
`basic_connection<any_stream>` 使用。连接不可复制；只能在没有交换进行时移动，被移动后的连接只能销毁、被赋值，或调用 `is_open()` 和 `close()`。

| 成员 | 作用 |
|:--|:--|
| 构造函数 | 接管一条已连接的流：`tcp::stream`、已完成握手的 `tls::stream`、`proxy::stream` 或 `any_stream`。使用 `options` 中的关闭字段。`options` 无效时抛出 `std::invalid_argument` |
| `request(outgoing)` | 校验并写出 `outgoing`，返回一个完整的最终响应 |
| `request(outgoing, informational)` | 同上，并在最终响应之前为每个 1xx 响应头调用 `informational` |
| `transport()` | 所拥有的流，供没有交换进行时做配置。不要直接读写它 |
| `is_open()` | 流是否打开、连接是否可以复用。不会探测对端 |
| `close()` | 立即关闭流；可重复调用。请在所属 context 上调用 |

`request` 按 [HTTP/1 页面](README.zh.md)描述的规则发送请求。HTTP/1.1 请求必须带有自己的 `Host`。使用支持 ALPN 的
`tls::stream`（直接使用或包在 `any_stream` 中）时，协商结果必须是 `http/1.1` 或为空。持久连接在上传请求正文的
同时读取响应。如果最终响应先收齐，就停止上传、返回该响应并停用连接。报告 `supports_concurrent_io()` 为假的流
（基于这类传输的 `tls::stream`、包装它的 `any_stream`）则先发完整个请求再读取响应，因此不读正文就提前应答的服务器
可能使这种上传停滞。每条连接同时处理一次交换。

当响应头和完整的 Content-Length 正文在一次读取中到达时，客户端直接从收到的字节中复制正文。
以 Content-Length 或分块编码界定的响应在请求已发完、双方都允许保持连接且解析器未读到多余字节时可以复用。
读到响应之后的多余字节会关闭连接，并设置 `response::close`。没有分帧的响应会一直读到服务器关闭连接。
常规的响应后关闭行为由 `client_options` 控制。交换失败时立即关闭连接。

`basic_connection<any_stream>` 在应用已经持有的流上运行同一个客户端：代理隧道、用户态 TCP 协议栈或其他协议层给出的流，
任何 [`byte_stream`](../net/README.zh.md#byte_stream) 都可以。把流移入 [`pace::any_stream`](../net/transports.zh.md#any_stream)
（它可以隐式转换）。对于 `https`，先在这条流上运行客户端 `tls::stream`，再包装它；其 ALPN 按上文检查。被包装的流
不必观察任务取消：调用方的取消或截止时间会关闭 `any_stream`，并以调用方的原因结束交换；上传期间到达的最终响应也会
关闭它，从而结束服务器已不再读取的写操作。结束连接的响应会用流的 `close_gracefully` 关闭它；被包装的类型没有该成员时，
改为发送 FIN 并有界地排空输入。

```cpp
// Sends one GET through `stream`, for example a tunnel that another proxy returned.
pace::task<unsigned> probe(pace::any_stream stream, bool https, const pace::tls::config& trust)
{
    if (https)
    {
        pace::tls::stream secure(std::move(stream), trust, pace::tls::role::client);
        co_await secure.handshake("www.gstatic.com");
        stream = std::move(secure);
    }
    pace::http1::basic_connection<pace::any_stream> client(std::move(stream));
    pace::http::request get{.method = "GET", .target = "/generate_204", .headers = {{"Host", "www.gstatic.com"}}};
    get.keep_alive = false;
    const auto reply = co_await client.request(std::move(get));
    co_return reply.status;
}
```

### 流式请求和响应

从 1.2.1 起，把 [`http::request_stream`](../http/README.zh.md#request_stream) 作为第二个参数传给
`request`，即可在 TCP、TLS、代理或 `any_stream` 上流式传输。保留 `request(req, {})` 原有语义。
让请求的 `body` 和 `trailers` 为空。设置 `receive`，每次 `upload` 返回一块数据，空串表示结束。
已知长度请设置 `content_length` 并严格匹配。未知长度的上传使用 HTTP/1.1 分块编码，只有这种上传可设
`trailers`。两方向各自受 `max_streamed_body_bytes` 限制。

`receive` 收到最终响应头后按需读取，空串表示结束，此时可读取尾字段。返回的响应保留元数据，正文为空。
并发传输收到提前返回的最终响应头会取消上传，上传回调应响应任务取消。无法并发读写时先发完请求。
取消、未完成的上传或未读完的响应都会关闭连接。无长度且未分块的响应读到对端关闭为止。

### 在已有连接上升级协议

从 1.2.2 起，`basic_connection::request_upgrade` 接受一个无正文的 HTTP/1.1 请求和可选的
`response_head_handler`。在 `Host` 和 `Upgrade` 中填写目标和一个协议，库会生成 `Connection: Upgrade`。
TCP、TLS、代理流和支持并发读写的 `any_stream` 均可使用。已有传输上的 TLS 握手要先完成。
用 `with_deadline` 包裹这个任务即可单独限制握手时间，取消未完成的交换会关闭连接。

返回的 `http1::upgrade_result` 含 `response` 和可选的 `tunnel`。若对端拒绝升级，按普通 HTTP 响应处理正文及复用。
成功切换后，原连接的 `is_open()` 为假。隧道独立持有传输，先交付与 101 一起读到的字节。
非法的 101 会关闭连接并抛出 `http::protocol_error`。

WebSocket 请求使用 GET、版本 13 和新生成的随机密钥。原样传递 Origin、Cookie、Authorization 和子协议列表。
`http1::valid_websocket_key` 检查密钥格式，`http1::websocket_accept` 计算应答值，密钥无效时抛出
`std::invalid_argument`。`http1::valid_websocket_protocol` 按大小写匹配逗号分隔的候选列表和选中值，
选中值为空表示未选择。升级时自动检查应答值和子协议。若主动提供扩展，应用需检查扩展参数。

### `client_close_policy`, `client_options`

```cpp
enum class client_close_policy
{
    no_wait,
    graceful
};

struct client_options
{
    client_close_policy close_policy = client_close_policy::no_wait;
    std::chrono::milliseconds close_linger{100};
    bool allow_http2 = true;
    const proxy::chain* proxy = nullptr;
    const tls::config* tls = nullptr;
};
```

持久连接使用关闭相关字段。持久连接和端点调用都拒绝非空 `tls`，并抛出 `std::invalid_argument`。HTTPS 端点调用仍通过单独的 `configuration` 参数接收配置。

| 成员 | 含义 |
|:--|:--|
| `close_policy` | 完整响应结束连接后如何关闭 |
| `close_linger` | `graceful` 策略的等待时间，不得为负 |
| `allow_http2` | 构建包含 HTTP/2 时，允许 `https://` URL 调用通过 ALPN 提供 HTTP/2 并以它应答 |
| `tls` | `https://` URL 的源站 TLS 配置。默认使用系统信任库。借用至调用完成 |
| `proxy` | 一次性调用和 URL 调用经过的[代理链](../proxy/README.zh.md)；为空时直连。只是借用：必须比调用活得更久。所有构建中都有声明；构建不含代理模块时，非空值会抛出错误码为 `std::errc::not_supported` 的 `std::system_error` |

关闭策略决定客户端在一条连接的最后一个响应之后如何关闭连接。

- `no_wait` 发送本端的 TCP FIN 或 TLS `close_notify`，不等待对端，然后释放流。这一步中的传输错误不会取代已经收到的响应；取消仍会传播。不使用 `close_linger`。
- `graceful` 等待对端关闭，最多 `close_linger`；为零时只发送一次关闭通知而不等待。关闭期间的错误和取消会传播。

两种策略都不会缩短以连接结束来界定的响应：它仍需要 TCP EOF，在 TLS 上则需要经过认证的 `close_notify`；没有它就结束的 TLS 连接属于截断错误。策略只作用于关闭阶段，从不作用于请求或响应读取，也不作用于保持连接的交换。

```cpp
pace::http1::connection client(
    std::move(connected_socket),
    {},
    {.close_policy = pace::http1::client_close_policy::graceful, .close_linger = std::chrono::milliseconds(25)}
);
```

## 函数

### 向端点发起的一次性调用

```cpp
task<http::response> async_fetch(
    io_context& io,
    tcp::endpoint endpoint,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    tcp::endpoint endpoint,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);
```

连接数字形式的 `endpoint`，以 `Connection: close` 发送一个请求，读取响应后关闭。不做 DNS 查询，也不解析 URL。`async_get` 发送 `GET target`；`async_fetch` 发送 `outgoing`，并强制把 `keep_alive` 设为 `false`。

请求没有 `Host` 时会自动添加：HTTP 使用端点地址，HTTPS 使用 `peer_name`；端口不是 80（HTTP）或 443（HTTPS）时附加端口，IPv6 地址加方括号（`[::1]:8080`）。你自己提供的 `Host` 会被保留。在 TLS 上，`peer_name` 用于验证证书，默认仅在它是 DNS 名称时发送 SNI。`endpoint` 只决定连接到哪里。`configuration` 选择信任和[验证模式](../tls/README.zh.md)；为它配置 ALPN `http/1.1`，或不配置 ALPN。

HTTPS 端点调用可以使用 TLS 1.3 早期数据。`configuration.max_early_data` 非零且没有设置代理时，这次交换只提供 ALPN `http/1.1`；`configuration.resume` 持有 `http/1.1` 票据时（保存 `on_ticket` 交付的票据即可），GET、HEAD 或 OPTIONS 请求作为 0-RTT 数据发出。早期请求收到 425 时，在不带早期数据的新握手上重试一次；ECH 被拒且服务器给出重试配置时，用这些配置重试一次。其他方法，以及未设置 `max_early_data` 的交换，都等握手完成后再发送。

```cpp
pace::tls::config trust;
pace::tls::load_verify_file(trust, "ca.pem");
auto reply = co_await pace::http1::async_get(io, trust, {"127.0.0.1", 8443}, "localhost", "/health");
```

### 协程中的 URL 调用

```cpp
task<http::response> async_fetch(
    io_context& io,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(
    io_context& io,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_fetch(
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    limits bounds = {},
    client_options options = {}
);
```

解析 `url`，主机是名字时进行解析，然后连接、发送一个请求并返回响应。一切都在 task 运行时发生，而不是在创建时。URL 决定目标和 `Host`；请求中不得包含 `Host` 字段。`async_post` 发送 `body`，`Content-Type` 为 `content_type`。不带 `io_context&` 的形式使用运行它们的 context。

`https://` URL 使用默认的 `tls::config`：依据系统根证书验证服务器，并提供 ALPN `http/1.1`。构建包含 HTTP/2、`allow_http2` 为 true 且没有设置代理时，调用还会提供 `h2`；服务器选择它时，交换改走 HTTP/2，响应的 `version` 为 `HTTP/2`。可以通过 `client_options::tls` 或单独的 `configuration` 参数指定 TLS 配置。调用在副本上设置 ALPN。同时指定两者或为明文 URL 指定配置会抛出 `std::invalid_argument`。URL 中的主机用于验证证书。默认将 DNS 名称作为 SNI 发送，IP 地址不发送 SNI。`tls::config::server_name` 可以单独覆盖或关闭 SNI。解析出的地址按顺序尝试，直到某个 TCP 连接成功；此后不再重试任何东西。URL 语法和其余规则见 [URL 客户端页面](../http/clients.zh.md#url-规则)。

### 直接调用

```cpp
[[nodiscard]] http::response fetch(
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response get(
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
[[nodiscard]] http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response get(
    const tls::config& configuration,
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
```

在调用线程上新建一个 `io_context`，运行对应的 URL 调用并返回其响应。`wait` 限制整个调用（DNS、连接、TLS、交换和关闭）；其 `timeout` 必须为正，`deadline` 和 `cancellation` 可以进一步缩短它（见 [`blocking_options`](../runtime/run.zh.md)）。`post` 和 `async_post` 也接受 `.tls = &trust`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 响应格式错误、被截断或超限 | `http::protocol_error`；连接被关闭。响应超出大小或数量限制时错误码为 `std::errc::message_size`，否则为 `std::errc::protocol_error` |
| 请求无效（方法、目标、版本、字段名或值、受管字段、`Expect`、`Upgrade`、`CONNECT`、HTTP/1.1 缺少 `Host`、不带 `chunked` 的 trailer） | 在写出任何内容之前抛出 `std::invalid_argument`；持久连接仍可使用 |
| 另一个 `request` 正在进行、连接已关闭或在其他 context 上调用 `request` | `std::logic_error` |
| `client_options` 无效（未知策略、`close_linger` 为负） | 构造函数或一次性调用抛出 `std::invalid_argument` |
| 构建不含代理模块却设置了 `client_options::proxy` | `std::system_error`，错误码 `std::errc::not_supported` |
| 传输或 TLS 错误、取消 | `std::system_error`；连接被关闭 |
| TLS 流协商出 `http/1.1` 以外的 ALPN 协议 | `std::invalid_argument` |
| URL 调用的错误（URL 错误、提供了 `Host`、缺少 TLS 或 DNS 支持） | 见 [URL 客户端页面](../http/clients.zh.md#错误) |
| 直接调用在运行中的 context 内进行、超时不为正、到达截止时间 | `std::logic_error`、`std::invalid_argument`、错误码为 `std::errc::timed_out` 的 `std::system_error` |

`http::protocol_error` 派生自 `std::system_error`：两者都要处理时，请先捕获它。

## 线程与并发

`basic_connection` 属于它的流所在的 context：在该 context 上或在它运行之前构造，从该 context 上的 task 调用 `request`，并在那里调用 `close`。同一时刻只能有一次交换；并发的第二个 `request` 会抛出异常，不影响第一个。不同的连接互相独立。一次性调用和 URL 调用运行在给定的（或正在运行它们的）context 上，可以同时运行任意多个。直接调用会阻塞调用线程，不得在 PACE context 的线程上运行。

## 生命周期与所有权

- `basic_connection` 拥有它的流。在 `request` 完成之前，连接、流以及流所属的 context 都必须保持存活且不被移动；销毁连接会关闭它。只能在空闲时移动连接。
- `request` 拥有它的请求。返回的 `response` 拥有自己的数据。
- 一次性调用和 URL 调用借用 `io_context&`、TLS 配置和代理链。请保持配置存活且不变，直到任务完成，包括任务尚未启动和挂起的时间。
- 直接调用借用这些对象到返回或抛出异常为止。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `limits` | 见 [HTTP/1 页面](README.zh.md#限制与默认值) |
| `client_options::close_policy` | `no_wait` |
| `client_options::close_linger` | 100 ms（仅 `graceful` 使用） |
| `client_options::allow_http2` | `true`（由包含 HTTP/2 的构建中的 `https://` URL 调用使用） |
| `client_options::proxy` | 空：直连 |
| `client_options::tls` | 空，使用系统信任库 |
| `async_get`（端点形式）的 `target` | `/` |
| `post` / `async_post` 的 `content_type` | `application/octet-stream` |
| 直接调用的超时（`blocking_options::timeout`） | 30 秒 |
| 协程调用的截止时间 | 无，只受调用方约束 |
| `https://` 的默认信任与 ALPN | 系统根证书，开启验证，ALPN `http/1.1`（以及 `h2`，见上文） |
| 每条连接同时进行的交换数 | 1 |

## 参见

- [HTTP/1](README.zh.md)、[HTTP/1 服务器](server.zh.md)
- [HTTP/1、HTTP/2 和 HTTP/3 的 URL 客户端](../http/clients.zh.md)、[HTTP 消息](../http/README.zh.md)
- [TCP](../net/tcp.zh.md)、[TLS](../tls/README.zh.md)、[DNS](../dns/README.zh.md)、[`pace::run` 与 `blocking_options`](../runtime/run.zh.md)
- 教程：[HTTP 客户端](../../tutorial/02-http-client.zh.md)、[TLS 与 DNS](../../tutorial/10-tls-and-dns.zh.md)；指南：[HTTP 实用做法](../../guides/http-recipes.zh.md)
- [RFC 9112，消息正文长度](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3)

## 代理连接

通过 `client_options::proxy`（`.proxy = &chain`）让一次性调用或 URL 调用经过出站代理链；持久连接忽略它。URL 接口访问 `http://` 源站时，最后一跳 HTTP 或 HTTPS 代理接收绝对形式的请求目标，
配置了代理凭据时附带认证字段。HTTPS 源站和最后一跳为 SOCKS 的路径使用隧道。代理链须存活到请求完成。 [代理选项](../proxy/README.zh.md)
