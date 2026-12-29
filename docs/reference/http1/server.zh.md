<!-- source-hash: 344f30bb5af6 -->
# HTTP/1 服务器

[English](server.md) · [HTTP/1](README.zh.md)

## 概述

`serve` 接受新连接，`serve_connection` 处理已有连接。二者都接受一个 [`http::handler`](../http/README.zh.md#handler)：缓冲式或流式可调用对象，或者同时注册了缓冲式和流式路由的路由器。基于 TLS 的 `serve` 在路由之前为每条连接完成握手；`serve_connection` 的 TLS 重载接受已完成握手的流。`server_options` 设置准入、单个请求的正文上限和超时。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http1.hpp>` | `http1`（默认开启）；`tls::stream` 与 `tls::config` 重载需要 `tls = true` |

缓冲式处理器会在收齐整个请求后运行。[流式路由](../http/router.zh.md)则可以在收到请求头时开始处理。消息规则和分帧错误见 [HTTP/1 页面](README.zh.md)。

每条连接复用一个最多 8 KiB 的缓冲区来读取请求头。在 POSIX TCP 上，已缓冲的定长响应可以用一次聚集写提交编码后的响应头和正文。写入操作持有两块缓冲区，直到所有字节发送完毕。完成后，工作线程可复用一块编码缓冲区和一块正文缓冲区，每块最多 16 KiB。

流式路由可在最后一次写入后调用 `body_writer::finish(trailers)`，在 HTTP/1.1 分块响应末尾发送
trailer 字段。开始响应时省略固定长度即可使用分块编码。
固定长度的响应发送完成后，中间件也可以调用一次 `body_writer::finish()`，包括代理转发的缓冲响应。

## 概要

```cpp
#include <pace/http1.hpp>

#include <chrono>
#include <string>

pace::task<pace::http::response> upload(pace::http::request request)
{
    co_return pace::http::text("received " + std::to_string(request.body.size()) + " bytes\n");
}

pace::task<void> run_server(pace::tcp::listener& listener)
{
    pace::http1::server_options options;
    options.admit = [](const pace::http1::request_head& head)
    {
        if (head.header("Authorization") != "Bearer example")
        {
            return pace::http1::admission::reject(pace::http::text("unauthorized\n", 401));
        }
        // A larger body limit for one path, the default for the others.
        return head.target == "/upload" ? pace::http1::admission::accept(16 * 1024 * 1024)
                                        : pace::http1::admission::accept();
    };
    options.header_timeout = std::chrono::seconds(10);
    options.request_timeout = std::chrono::seconds(15);
    options.send_timeout = std::chrono::seconds(30);
    co_await pace::http1::serve(listener, upload, options);
}
```

## 类型

### `http::handler`

```cpp
class handler  // from <pace/http/router.hpp>
{
public:
    handler() noexcept = default;
    template <class Function>
    handler(Function&& function);  // buffered or streaming callable, router or service
    task<response> operator()(request incoming) const;
    [[nodiscard]] explicit operator bool() const noexcept;
};
```

服务器为每个请求运行的对象，详见 [HTTP 页面](../http/README.zh.md#handler)。它可以从以下对象隐式转换：缓冲式可调用对象（接收 `request` 或不接收参数，返回 `response` 或 `task<response>`）、流式可调用对象 `task<void>(request, body_reader&, body_writer&)`、[`router`](../http/router.zh.md)，以及带有 const `as_handler()` 成员的服务。各副本共享同一个可调用对象。

缓冲式处理器（或路由器中的缓冲式路由）接收完整的请求并返回完整的响应。流式可调用对象（或路由器中的流式路由）在请求头通过校验和准入后开始运行，通过 `body_reader` 读取正文，通过 `body_writer` 写出响应（见[边读请求边写响应](../http/router.zh.md#边读请求边写响应)）。包装并调用另一个处理器的 lambda 是缓冲式处理器，它所调用的路由也因此变成缓冲式；要保留流式路由，请直接传入路由器本身。

### `server_options`

```cpp
struct server_options
{
    limits bounds{};
    std::function<admission(const request_head&)> admit{};
    std::optional<std::chrono::milliseconds> header_timeout = std::chrono::seconds(60);
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    http::handler_error_callback on_error{};
};
```

| 成员 | 含义 |
|:--|:--|
| `bounds` | 接收[限制](README.zh.md#limits) |
| `admit` | 对每个请求在其头部校验通过之后、读取正文之前调用。为空表示全部接受，正文上限为 `bounds.max_body_bytes` |
| `header_timeout` | 等待每个请求头的时间，包括请求到来之前的空闲时间；默认 60 秒，为空表示不限 |
| `request_timeout` | 接收一个请求的绝对预算；默认 5 分钟，为空表示不限 |
| `send_timeout` | 因客户端不读取而使响应写出毫无进展的最长时间；默认 60 秒，为空表示不限 |

设置了的超时必须为正，否则 `serve` 和 `serve_connection` 抛出 `std::invalid_argument`。

流式路由通过 `bounds.max_streamed_body_bytes` 为每个方向设置可选总上限。准入结果可以进一步限制
接收的流式正文。分块数量和分块大小行的限制照常生效。

在[共享网关监听器](../gateway/README.zh.md)上，首个请求头还须在监听器的接入期限内到达。
同一连接上的后续请求使用各自的请求期限。

**请求头超时。** 从连接开始或上一个响应结束时起算，直到下一个请求头完整到达，因此它也是 keep-alive 连接的空闲上限。空闲超过它的连接会被关闭，`serve_connection` 正常返回；只发来部分请求头的连接则以 `std::errc::timed_out` 失败。

**请求超时。** 与请求头超时同时开始，涵盖等待请求、读取请求头、准入以及接收正文和尾字段。流式路由通过 `body_reader` 读取时沿用同一个绝对截止时间，直到接受隧道为止；两次读取之间取消计时器。如果处理器超过截止时间才继续读，下一次读取会失败。下一个请求还没有任何字节到达时，到期会像请求头超时一样安静地结束连接。

**发送超时。** 限制响应写出因客户端不读取而毫无进展的时间，与 nginx 的 `send_timeout` 相同。它不是整个响应的预算：只在写出进行期间计时，因此只要客户端持续读取，向慢速客户端发送大文件就不会被中断。在 TCP 上，套接字接收的每个字节都算作进展。在 TLS（以及代理流）上，进展以每 64 KiB 响应数据为单位观察，这也是一次 TLS 写出加密并发送的上限，因此客户端在每个周期内必须接收 64 KiB。处理器耗费的时间以及流式响应（例如 server-sent events）两次写出之间的间隔都不计入。缓冲式响应、流式写出、错误应答和准入拒绝都受它约束。写出会登记到每个 `io_context` 一个的定时器上，只要该上下文上有响应写出在进行，它就按最短发送超时的四分之一为间隔计时：能被传输层立即接收的响应既不读时钟也不单独设定时器，连接最多大约晚四分之一个超时关闭。优雅关闭有独立的上限。

到期时，服务器关闭连接并取消挂起的 I/O。发送超时到期时，流式处理器中挂起的 `body_writer` 写出以 `std::system_error` 失败。已写出一部分的响应保持不完整。处理器在开始响应前以及流式响应两次写出之间的工作可用 `with_deadline` 单独限制。TCP accept 和 TLS 握手不在这些预算之内。同步回调 `admit` 返回后，PACE 会检查是否到期。

请求正文尚未读完时，流式错误应答（状态码 400 及以上）或响应头设置了 `close = true` 的应答会发送 `Connection: close`。如果处理器在已经开始发送持久连接的响应后停止读取，服务器会在响应完成后关闭连接。完整应答写出后若上传仍未结束，服务器会先半关闭写端，最多等待对端关闭 100 ms，并在此期间最多丢弃 64 KiB 的额外输入。

### `request_head`

```cpp
struct request_head
{
    std::string_view method;
    std::string_view target;
    std::string_view version;
    std::span<const http::header_field> headers;
    std::optional<std::size_t> content_length;
    bool chunked = false;
    bool keep_alive = true;
    const http::connection_info* connection = nullptr;
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
    http::target_form form = http::target_form::origin;
};
```

传给 `admit` 的、已经过校验的请求头。请求行、头部字段和分帧已经通过 [HTTP/1 页面](README.zh.md#错误)中的检查；格式错误的输入永远不会进入准入。`content_length` 是声明的长度，chunked 请求或没有长度的请求为空。`connection` 借用该请求的传输信息（对端和本地地址、TLS 服务器名、PROXY 头）。`header(name)` 返回第一个名字在忽略 ASCII 大小写时匹配的字段值，没有则返回空视图。所有视图、span 和 `connection` 只在 `admit` 调用期间有效，需要保留的内容请复制。此时还没有消费任何正文字节，但解析器最后读到的数据块（最多 8 KiB）可能已经包含部分正文或流水线中的后续字节。如果 TLS 数据块包含完整的请求头，解析器会直接读取已认证的明文，并保留请求头之后的字节。写入缓冲式 HTTPS 响应之前，服务器会让出执行机会，使其他已就绪的连接能先读取请求。对于响应头与正文分开存放的缓冲式响应，TLS 直接将两者依次复制到记录中。

对于绝对形式的 HTTP 请求目标，准入回调和处理器收到的目标是 URI 的路径和查询串，`Host` 取自 URI 的 authority，
并替换客户端发来的 `Host` 字段。服务端根据 URI 的 scheme 确定默认端口。`form`（此处以及 `http::request` 中）说明目标以哪种
[形式](../http/README.zh.md#target_form)到达，因此正向代理可以拒绝并非发给代理的 origin 形式请求；处理器的
`request::target_scheme` 和 `target_authority` 按收到原样保留绝对形式的 scheme 和 authority。没有路径和查询串的绝对形式
`OPTIONS` 得到目标 `*`。绝对形式的目标带 userinfo 或 IPv6 zone 标识时，以及 `*` 配合 `OPTIONS` 以外的方法时，服务器应答 400。

### `admission`

```cpp
struct admission
{
    std::optional<std::size_t> max_body_bytes;
    std::optional<http::response> rejection;

    [[nodiscard]] static admission accept(std::optional<std::size_t> maximum = {});
    [[nodiscard]] static admission reject(http::response result);
};
```

`admit` 返回的决定。

- `accept(n)` 以 `n` 字节为上限读取本请求的正文，只对这个请求生效。`n` 可以大于也可以小于 `bounds.max_body_bytes`。`accept()` 沿用 `bounds.max_body_bytes`；`accept(0)` 只允许空正文。超过上限的 Content-Length 在读取正文之前就以 413 应答；chunked 正文在每个分块大小行处检查，在读取该分块之前。其他限制不变，这个上限也不会延续到同一连接上的下一个请求。
- `reject(result)` 立即发送 `result`，不读取正文也不运行处理器，并且无论 `result.close` 为何值都会关闭连接。随后的优雅关闭可能丢弃未读的正文。

### 流式响应

边发送边生成正文的响应由流式处理器产生。处理器先以响应头（状态码、`content_type`、头部字段；`body` 和 `trailers` 为空）以及已知时的正文长度调用 `body_writer::start`，再对每一段正文等待 `body_writer::write` 完成。声明的长度以 Content-Length 发送；没有声明长度时，HTTP/1.1 使用分块编码，HTTP/1.0 在正文之后关闭连接。每次写入都在发送完毕后才完成，因此服务器最多只持有正文的一段（内核和 TLS 另有各自有界的缓冲）。对 `HEAD` 以及状态码 204、205、304，只发送响应头，写入的字节被丢弃。`body_writer` 的完整约定见 [HTTP 页面](../http/README.zh.md)。

处理器返回时响应即告完成。在调用 `start` 之前返回，或在写满声明长度之前返回，都是错误：前者服务器应答 500，后者关闭连接。处理器在 `start` 之后抛出异常同样会关闭连接；在部分响应之后不会再写第二个响应。

```cpp
#include <pace/http1.hpp>

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

pace::task<void> backup(pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer)
{
    std::ifstream file("backup.tar", std::ios::binary | std::ios::ate);
    if (!file)
    {
        constexpr std::string_view missing = "no backup\n";
        co_await writer.start({.status = 404}, missing.size());
        co_await writer.write(missing);
        co_return;
    }
    const auto size = static_cast<std::size_t>(file.tellg());
    file.seekg(0);
    co_await writer.start({.content_type = "application/octet-stream"}, size);
    std::string piece(64 * 1024, '\0');
    for (std::size_t left = size; left != 0;)
    {
        file.read(piece.data(), static_cast<std::streamsize>(std::min(left, piece.size())));
        const auto count = static_cast<std::size_t>(file.gcount());
        if (count == 0)
        {
            throw std::runtime_error("backup shrank while it was sent");
        }
        co_await writer.write(std::string_view(piece).substr(0, count));
        left -= count;
    }
}

pace::task<void> run_server(pace::tcp::listener& listener)
{
    pace::http::router routes;
    routes.get("/backup", backup);
    co_await pace::http1::serve(listener, routes);
}
```

长度取自读取正文所用的同一个已打开文件。保持文件打开并不能阻止其他写入者修改它；如果文件变短，处理器抛出异常，连接随之关闭。读取文件时会阻塞连接的事件循环；较大或较慢的读取请移到其他线程。

## 函数

### `serve_connection`

```cpp
task<void> serve_connection(tcp::stream stream, http::handler handle, server_options options = {});
task<void> serve_connection(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::span<const std::byte> pre_read
);
// With PACE_HAS_TLS:
task<void> serve_connection(tls::stream stream, http::handler handle, server_options options = {});
```

在一条连接上服务请求，直到连接结束。task 拥有这个流和处理器。它会开启 `TCP_NODELAY`。请求逐个读取、处理和应答；已经收到的流水线请求会被保留并按顺序服务。在结束连接的响应之后，流会被优雅关闭（半关闭，然后最多丢弃 100 ms、64 KiB 的输入）。

- 带 `pre_read` 的重载先解析 `pre_read`（已经从连接中读出的字节，例如[代理交接](#代理连接)的前缀），然后再读取套接字。它在返回前复制 `pre_read`。
- `tls::stream` 必须已经完成握手，且协商出的 ALPN 协议必须是 `http/1.1` 或没有；否则 task 在读取请求之前抛出 `std::invalid_argument`。

处理器抛出的异常变成 500，格式错误或超限的请求得到相应的应答（400、413、431 等）；二者都会关闭连接。对端在两个请求之间关闭或重置连接、连接空闲超过 `header_timeout`（或 `request_timeout`）而没有开始新请求，或者某个响应关闭了连接时，task 正常返回。请求进行中的传输和 TLS 错误、在请求或响应期间到期的超时，以及取消，都以 `std::system_error` 传播出来。`server_options` 中有不为正的超时时，task 开始时抛出 `std::invalid_argument`。

### `serve`

```cpp
task<void> serve(tcp::listener& listener, http::handler handle, server_options options = {});
task<void> serve(io_context& io, tcp::endpoint endpoint, http::handler handle, server_options options = {});
// With PACE_HAS_TLS:
task<void> serve(
    tcp::listener& listener,
    const tls::config& configuration,
    http::handler handle,
    server_options options = {}
);
```

循环接受连接，为每条连接在独立的 task 中运行 `serve_connection`，并使用处理器的副本；这些副本共享同一个可调用对象。各连接相互隔离：一条连接的错误（包括超时到期）只结束这条连接。所有已接受的连接都属于这次调用：停止接受时它们被取消，`serve` 要等它们全部结束后才返回。`server_options` 无效时，task 抛出 `std::invalid_argument`。

- 监听器重载借用监听器，监听器必须比 task 活得更久。监听器被关闭或 task 被取消（例如停止 context）时停止接受，`serve` 随即正常返回。其他 accept 错误会被抛出。
- TLS 重载用 `configuration` 包装每个已接受的套接字，并在该连接自己的 task 中进行握手，因此一次缓慢的握手不会拖慢其他客户端。调用前配置好证书（如果提供 ALPN，还要包含 `http/1.1`）。握手失败只结束那一条连接。
- `io_context&, tcp::endpoint` 重载自行创建并拥有监听器。它在 task 开始运行时才绑定，而不是在创建时，绑定错误从 task 中抛出。如果需要立即得到绑定错误、得知临时端口号、使用 TLS 或单独关闭监听器，请自己创建监听器。

没有连接数上限，没有连接注册表，也没有内置的进行中请求排空：关闭监听器会取消它所接受的连接。需要自定义关闭策略时，自己编写 accept 循环，并用 `with_task_group` 管理这些连接（见[结构化并发](../runtime/structured-concurrency.zh.md)）。

## 错误

可通过 `server_options::on_error` 注册[处理函数异常回调](../http/README.zh.md)。下文描述默认行为。

| 情况 | 结果 |
|:--|:--|
| 请求格式错误或超限 | 按[分帧表](README.zh.md#错误)中的状态码应答，然后关闭 |
| 处理器抛出异常（包括空的 `http::handler`） | 500 `Internal Server Error\n`，然后关闭 |
| 缓冲式处理器或 `admit` 抛出错误码为 `operation_canceled` 的 `std::system_error` | 不应答；异常从 `serve_connection` 传播出来 |
| `admit` 抛出其他异常 | 500，然后关闭 |
| 响应元数据无效（状态码不在 200–599、受管或无效字段、不带 `chunked` 的 trailer、流式响应头带正文） | 以 500 代替该响应，然后关闭 |
| 流式处理器在 `start` 之后抛出异常、写入超过声明的长度，或在写满之前返回 | 关闭连接；在部分响应之后不会再写第二个响应 |
| 流式处理器抛出 `std::system_error`（例如其读写中的传输错误），`body_reader` 报告的请求正文错误除外 | 不应答；异常从 `serve_connection` 传播出来 |
| 对端在两个请求之间关闭或重置连接，或连接空闲超过 `header_timeout` | 关闭连接；`serve_connection` 正常返回 |
| 请求头、请求或发送超时在请求或响应期间到期 | 关闭连接，不应答；`serve_connection` 抛出 `std::system_error`（部分请求头超时和发送超时的错误码为 `std::errc::timed_out`） |
| 请求期间的传输或 TLS 错误、取消 | `serve_connection` 抛出 `std::system_error` |
| TLS 流协商出 `http/1.1` 以外的 ALPN 协议 | `serve_connection` 抛出 `std::invalid_argument` |
| `serve` 下某条连接的任何错误 | 只结束这条连接 |
| 取消或监听器关闭以外的 accept 错误 | 从 `serve` 抛出 |
| `server_options` 中有不为正的超时 | `serve` 或 `serve_connection` 抛出 `std::invalid_argument` |
| 绑定错误（`serve(io, endpoint, …)`） | task 抛出 `std::system_error` |

一条连接的错误不会停止其他连接。没有日志钩子。已写出的应答只表示本地套接字接受了它，不代表对端一定收到。

## 线程与并发

一切都在监听器的 context 上运行。同一连接上的请求依次处理；各连接是独立的 task，在该 context 上交错执行。要使用多个线程，请在每个 worker context 上各运行一个监听器和一个 `serve`（见[应用页面](app.zh.md)中的 `app::run_workers`）；这时处理器副本会在不同线程上同时运行，必须同步它们共享的状态。`admit` 是在事件循环线程上的同步调用。

## 生命周期与所有权

- `serve_connection` 拥有它的流、处理器和选项，并复制 `pre_read`。
- `serve` 把处理器复制到每条连接中。它借用监听器，TLS 重载还借用 `tls::config`；二者以及运行 task 的 context 都必须比它活得更久。
- 流式处理器的 `body_reader` 和 `body_writer` 只在处理器返回之前有效。
- `request_head` 中的视图只在 `admit` 调用期间有效。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `limits` | 见 [HTTP/1 页面](README.zh.md#限制与默认值) |
| `server_options::header_timeout` | 60 秒 |
| `server_options::request_timeout` | 5 分钟 |
| `server_options::send_timeout` | 60 秒 |
| `server_options::admit` | 空：所有请求都以 `bounds.max_body_bytes` 接受 |
| 套接字读取大小 | 8 KiB |
| 最后一个响应之后的优雅关闭 | 最多 100 ms，最多丢弃 64 KiB 输入 |
| 并发连接数 | 不限 |

## 参见

- [HTTP/1](README.zh.md)、[HTTP/1 客户端](client.zh.md)、[HTTP/1 应用](app.zh.md)、[正向代理服务器](forward-proxy.zh.md)
- [路由](../http/router.zh.md)、[网关服务](../gateway/README.zh.md)
- [TCP](../net/tcp.zh.md)、[TLS](../tls/README.zh.md)、[结构化并发](../runtime/structured-concurrency.zh.md)
- 教程：[HTTP 服务器](../../tutorial/03-http-server.zh.md)、[优雅关闭](../../tutorial/09-graceful-shutdown.zh.md)

## CONNECT 与接管传输

通过 `routes.add("CONNECT", "/", handler)` 注册流式处理器。`request.target` 是 authority 形式的目标。
先鉴别客户端身份、检查访问策略，再连接允许的上游，然后调用 `co_await writer.accept_tunnel()`。
该调用发送没有 HTTP 正文分帧的 200，并返回符合 `pace::byte_stream` 的 `http::tunnel`。
需要拒绝时，使用 `writer.start()` 发送普通 HTTP 应答。对于协商好的 HTTP/1 Upgrade，传入含已选 `Upgrade`
字段的 101 应答头。

在读取正文或开始应答前调用 `co_await writer.takeover()`，不发送 HTTP 应答头即可接管连接。先读到的是
解析器读过请求头边界的字节。已经读入的流水线请求也作为原始字节交给处理器。传输可用至处理器返回，所有
未完成的 I/O 须在返回前结束。TCP 和 `tls::stream` 隧道支持并行读写，原生 TLS 流仍按自身的串行规则操作。

要在处理器返回后继续使用连接，传入 `http::tunnel_ownership::owned`：
`co_await writer.accept_tunnel({.status = 200}, http::tunnel_ownership::owned)` 或
`co_await writer.takeover(http::tunnel_ownership::owned)`。此时隧道拥有 TCP 或 TLS 传输以及解析器在请求头之后已读入的字节；
处理器返回时，服务器的连接 task（`serve_connection` 或监听器上的该连接）随之结束，但不关闭传输。应用在处理器所在 context 上用 `tunnel.context().spawn(…)` 启动的 task 中转发该隧道，因此正向代理可以把每个会话交给自己的路由；[`serve_proxy`](forward-proxy.zh.md) 就是现成的这种代理。
被取得的连接不再属于服务器：不计入 `http::app` 监听器的 `max_connections`，优雅停止不会排空它，处理器返回后取消服务器也不会关闭它，
服务器的各项超时也不再适用。它仍然属于自己的 context：`http::app::run` 停止工作 context 时，其上的会话会被取消。在 TLS 上，
丢弃隧道前请先用 `shutdown_write()` 结束会话，否则客户端收不到 `close_notify`。在 HTTP/2 和
HTTP/3 上，同样的调用以 `std::logic_error` 失败。[隧道所有权](../http/README.zh.md#tunnel_ownership)

`request.connection` 提供客户端和监听地址、可用的 TLS 服务器名以及受信任的 PROXY 信息。通过 `http1::serve_connection()` 可在 CONNECT 隧道内的 TLS 流上提供 HTTP/1 服务。
底层传输没有 TCP 地址时，两端地址留空。准入回调可通过
`request_head::connection` 在调用期间借用相同的信息。[PROXY 监听配置](../net/tcp.zh.md)

## 代理连接

SOCKS5 共端口监听器可将已接收的套接字和已读前缀交给 `http1::serve_connection(socket, handle, options, prefix)`。前缀是 `std::span<const std::byte>`，调用在返回前复制它。HTTP 解析器先处理前缀，再读取套接字。 [代理选项](../proxy/README.zh.md)
