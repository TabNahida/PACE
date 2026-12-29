<!-- source-hash: 1c35237ce318 -->
# HTTP 消息与处理器

[English](README.md) · [参考](../README.zh.md)

## 概述

HTTP 中与协议版本无关的部分：HTTP/1、HTTP/2 和 HTTP/3 共用的请求与响应类型、处理器类型、流式正文端点、隧道和路由器，因此同一个处理器可以服务所有协议版本。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http.hpp>`（内容在 `<pace/http/types.hpp>`：`request`、`response`、`scheme`、`target_form`、`connection_info`、`protocol_error`、`request_refused`；`<pace/http/header_map.hpp>`：`header_map`、`header_field`；`<pace/http/body.hpp>` 和 `<pace/http/datagram.hpp>`：`body_reader`、`body_writer`、`tunnel_ownership`、`request_stream`、`tunnel`、`datagram_tunnel`；`<pace/http/authorization.hpp>`：`basic_credentials`、`parse_basic_authorization`、`basic_authorization`；`<pace/http/router.hpp>`：`handler`、`router`） | 始终包含 |

具名模块为 `pace.http`。所有名字都在命名空间 `pace::http` 中，这里只放对每个 HTTP 版本含义都相同的名字；头文件必须声明的实现辅助位于 `pace::http::detail`，不属于 API。本模块不含网络代码，各协议模块在这些类型之上、在各自的命名空间中提供服务器和客户端：

| 协议 | 头文件 | 命名空间 | 参考 |
|:--|:--|:--|:--|
| HTTP/1.0 与 HTTP/1.1 | `<pace/http1.hpp>` | `pace::http1` | [HTTP/1](../http1/README.zh.md) |
| HTTP/2 | `<pace/http2.hpp>` | `pace::http2` | [HTTP/2](../http2/README.zh.md) |
| HTTP/3 | `<pace/http3.hpp>` | `pace::http3` | [HTTP/3](../http3/README.zh.md) |

本模块的页面：

| 页面 | 内容 |
|:--|:--|
| 本页 | 消息（`request`、`response`、`header_map`、`connection_info`、`scheme`、`target_form`）、`text`/`html`/`json`、Basic 凭据、`protocol_error`、`handler`、`body_reader`/`body_writer`、`tunnel_ownership`、`request_stream`、`tunnel`、`datagram_tunnel` |
| [路由](router.zh.md) | `make_handler`、`router`：处理器适配、字面路径、命名参数和可选 RE2 |
| [URL 客户端](clients.zh.md) | 统一客户端：`client`、`pool_options` 以及 URL 调用 `http::get`/`post`/`fetch` 与 `async_get`/`async_post`/`async_fetch`（`<pace/http_client.hpp>`） |
| [多协议服务器](app.zh.md) | `app`、`site` 及其选项：HTTP/1.1、HTTP/2 与 HTTP/3 监听器，虚拟主机，证书，优雅停止（`<pace/http/app.hpp>`，模块 `pace.gateway`） |

## 概要

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

int main()
{
    pace::http::router routes;
    routes.get("/hello", [] { return pace::http::text("hello\n"); });

    // The same router can be passed to pace::http1::serve, pace::http2::serve or pace::http3::serve.
    // Here it is called directly.
    auto reply = pace::run(routes(pace::http::request{.method = "GET", .target = "/hello"}));
    return reply.status == 200 && reply.body == "hello\n" ? 0 : 1;
}
```

## 类型

### `header_field`

```cpp
struct header_field
{
    std::string name;
    std::string value;
    bool never_index = false;
};
```

一个头部字段或尾字段，两个字符串都拥有各自的内容。字段名保持线上或应用给出的原样拼写。
HTTP/2 和 HTTP/3 收到的字段名为小写，并拼接请求中的 Cookie 字段。其他重复字段按插入顺序保留。
HPACK 和 QPACK 在接收时保留 `never_index`，发送时遵循该标记。转发时复制整个字段即可保留标记。

### `header_map`

```cpp
class header_map
{
public:
    header_map() = default;
    header_map(std::initializer_list<header_field> fields);

    std::size_t size() const noexcept;
    bool empty() const noexcept;
    header_field* begin() noexcept;              // and const overloads
    header_field* end() noexcept;
    header_field& operator[](std::size_t index) noexcept;
    header_field& front() noexcept;
    header_field& back() noexcept;

    void clear() noexcept;
    void reserve(std::size_t capacity);
    void push_back(header_field field);
    void append(std::string name, std::string value);
    void set(std::string name, std::string value);
    std::size_t remove(std::string_view name) noexcept;
    [[nodiscard]] bool contains(std::string_view name) const noexcept;
    [[nodiscard]] auto get_all(std::string_view name) const noexcept;
    template <class Predicate>
    void erase_if(Predicate predicate);

    const header_field* find(std::string_view name) const noexcept;
    const header_field* find(header_names::folded_name name) const noexcept;
    std::string_view get(std::string_view name) const noexcept;
};
```

头字段和尾字段按插入顺序连续存储，第一个字段直接放在对象内。字段名比较忽略 ASCII 大小写。`find(name)` 返回指向第一个匹配字段的指针，找不到时返回 `end()`。`header_names` 中的常量（如 `header_names::set_cookie`）已折叠为小写，比较更快。`get(name)` 借用第一个值，`contains(name)` 可区分空值和字段缺失。`get_all(name)` 按顺序逐个返回同名字段的值，不会合并。返回的范围及其值仅在容器未修改且仍存活时有效。`operator[]`、`front()` 和 `back()` 不检查边界。

用 `append(name, value)` 逐项追加 `Set-Cookie` 等字段。需要指定 `never_index` 时用 `push_back(field)`。`set(name, value)` 在第一个匹配位置用传入的拼写替换所有同名字段，任何一个匹配字段带有 `never_index` 时保留该标记，没有匹配项时追加。`remove(name)` 删除全部同名字段并返回删除数量，按其他条件删除可用 `erase_if(predicate)`。

### `connection_info`

```cpp
struct connection_info
{
    bool secure = false;
    std::uint16_t authority_default_port = 0;
    std::string server_name{};
    std::optional<tcp::endpoint> peer{}, local{};
    std::shared_ptr<const proxy_protocol::header> proxy_header{};
};
```

服务器在同一连接的各个请求之间共享的传输元数据，经由 `request::connection` 提供。`secure` 在 TLS 和 QUIC 上为 true。`server_name` 是 TLS SNI 名称，没有时为空。`peer` 和 `local` 是传输层具有的套接字端点。`proxy_header` 是从受信任的负载均衡器收到的 [PROXY protocol](../net/tcp.zh.md#proxy-协议) 头部，没有时为空指针。`authority_default_port` 仅当请求给出了与传输层不同的显式 scheme（HTTP/1 的 absolute-form 目标，或 HTTP/2、HTTP/3 的 `:scheme`）时才非零，取值为该 scheme 的默认端口，虚拟主机路由用它处理不带端口的 authority。

### `scheme`

```cpp
enum class scheme { http, https };
```

连接服务的 URI scheme：`http`，或基于 TLS 的 `https`。`http2::connection` 运行在 `http::tunnel` 之上时需要传入它，用来设置请求的 `:scheme`。

### `target_form`

```cpp
enum class target_form { origin, absolute, authority, asterisk };
```

收到的请求目标所用的形式（RFC 9112 第 3.2 节），记录在 `request::form` 中；HTTP/1 上也记录在 `http1::request_head::form` 中：

| 值 | 目标 | 发送方 |
|:--|:--|:--|
| `origin` | `/path?query` | 直接访问源服务器的客户端 |
| `absolute` | `http://example.com:8080/path?query` | 通过正向代理访问的 HTTP/1 客户端 |
| `authority` | `example.com:443` | 不带协议的 `CONNECT` |
| `asterisk` | `*` | 针对整个服务器的 `OPTIONS` |

只有 HTTP/1 有 absolute 形式。HTTP/2 和 HTTP/3 无论客户端意图如何，每个请求都用 `:scheme` 和 `:authority` 携带 scheme 和 authority，因此它们的服务器对不带 `:protocol` 的 CONNECT 报告 `authority`，对路径 `*` 报告 `asterisk`，其余（包括扩展 CONNECT）一律报告 `origin`。

### `request`

```cpp
struct request
{
    std::string method;
    std::string target;
    std::string version;
    header_map headers{};
    std::string body;
    bool keep_alive = true;
    header_map trailers{};
    bool chunked = false;
    bool early_data = false;
    std::string connect_protocol{};
    std::shared_ptr<const connection_info> connection{};
    target_form form = target_form::origin;
    std::string target_scheme{};
    std::string target_authority{};

    [[nodiscard]] std::string_view path() const noexcept;
    [[nodiscard]] std::string_view query() const noexcept;
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
};
```

| 成员 | 含义 |
|:--|:--|
| `method` | 原样的方法 token，区分大小写（`GET`、`POST` 等） |
| `target` | origin 形式的请求目标，即路径加可选查询串（`/a/b?x=1`），从不做 URL 解码 |
| `version` | HTTP/1 上为 `HTTP/1.0` 或 `HTTP/1.1`；收到的 HTTP/2、HTTP/3 请求为 `HTTP/2` 或 `HTTP/3`。HTTP/1 客户端把空版本视为 `HTTP/1.1` |
| `headers` | 协议自行管理的字段以外的头部字段。收到的 HTTP/2、HTTP/3 请求中，`:authority` 伪头部以 `host` 字段出现。请求的 `Content-Type` 是这里的普通字段 |
| `body` | 已去除分帧的完整正文（不含分块边界），可以是二进制 |
| `keep_alive` | 仅 HTTP/1：本次交换后是否保持连接 |
| `trailers` | trailer 字段，与 `headers` 分开存放 |
| `chunked` | 仅 HTTP/1：正文已经或将要以 chunked 传输编码发送 |
| `early_data` | 收到的这个请求有部分字节作为 TLS early data（0-RTT）到达，攻击者可以重放它；服务器对不安全的方法应答 425。由 HTTP/1 和 HTTP/3 服务器设置。HTTP/2 上恒为 `false`，因为其服务器不接受 early data |
| `connect_protocol` | HTTP/2 或 HTTP/3 扩展 CONNECT 的协议名（`websocket`、`connect-udp` 等）。常规请求将其留空 |
| `connection` | 请求所在连接的 [`connection_info`](#connection_info)，由服务器提供时才有；客户端构造的请求中为空指针 |
| `form` | 服务器收到目标时所用的 [`target_form`](#target_form)；客户端构造的请求中为 `origin`，客户端忽略它 |
| `target_scheme` | 仅 absolute 形式：目标的 scheme，小写的 `http` 或 `https`；其他情况为空 |
| `target_authority` | 仅 absolute 形式：按收到原样保存的目标 authority（`Example.COM:8080`），它替换客户端发来的 `Host`；其他情况为空。大小写和显式写出的默认端口都会保留：与允许列表比较前请先规范化 |

HTTP/1 服务器把 absolute 形式的目标转换为 origin 形式的 `target`，加上存放其 authority 的 `Host` 字段，并替换客户端发来的 `Host`，因此路由和处理器的工作方式与 origin 形式的请求相同。`form`、`target_scheme` 和 `target_authority` 保留收到的内容：正向代理可以凭 `form` 区分 `GET http://example.com/ HTTP/1.1` 与带 `Host: example.com` 的 `GET / HTTP/1.1`，并从 `target_authority` 得到目的地（CONNECT 的目的地在 `target` 中）。absolute URI 既无路径也无查询串的 `OPTIONS`（`OPTIONS http://example.com:8001 HTTP/1.1`）询问的是整个服务器：它的 `target` 为 `*`，即代理应转发的形式（RFC 9112 第 3.2.4 节），`form` 仍为 `absolute`。absolute URI 带 userinfo（`user@`）、IPv6 zone 标识（`[fe80::1%25eth0]`）、片段，或 scheme 不是 `http`、`https` 时，服务器应答 400；asterisk 形式配合 `OPTIONS` 以外的方法时也应答 400。

`path()` 和 `query()` 分别借用 `target` 中第一个 `?` 前后的原始字节。缺少查询串时，`query()` 返回空视图。路由和转发保留转义，因而 `path_param()` 中的 `%2F` 仍属于同一个路径段。可用 `percent_decode()` 显式解码捕获值，或用 `parse_query(req.query())` 读取查询参数。

`header(name)` 返回 `headers` 中第一个名字与 `name` 在忽略 ASCII 大小写时相等的字段值，没有时返回空视图，因此缺失的字段与空值字段无法区分。该视图指向请求内部，请求被修改或销毁前应先复制。不查找 trailer。

### `response`

```cpp
struct response
{
    unsigned status = 200;
    std::string body;
    std::string content_type = "text/plain; charset=utf-8";
    header_map headers{};
    bool close = false;
    std::string version{};
    header_map trailers{};
    bool chunked = false;
    std::optional<std::uint64_t> representation_length{};
    bool handoff = false;
    std::shared_ptr<const std::string> shared_body{};

    [[nodiscard]] std::string_view body_view() const noexcept;
    [[nodiscard]] std::string take_body();

    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
};
```

| 成员 | 含义 |
|:--|:--|
| `status` | 状态码。服务器响应必须在 `[200, 599]` 内 |
| `body` | 完整正文 |
| `content_type` | 响应的 `Content-Type`，见下文 |
| `headers` | 其他头部字段。分帧字段（`Content-Length`、`Transfer-Encoding`、`Connection`、`Trailer`）由协议管理，不得加入。这里的 `Content-Type` 或 `Date` 会取代服务器本来要发送的那个，见下文 |
| `close` | 仅 HTTP/1。服务器响应中为 `true` 表示发送后关闭连接；收到的响应中为 `true` 表示连接不能复用 |
| `version` | 收到的响应中为对端版本（`HTTP/1.0`、`HTTP/1.1`、`HTTP/2`、`HTTP/3`）。默认为空，表示“不是收到的”。服务器响应忽略此字段：HTTP/1 服务器总是写出 `HTTP/1.1` 状态行 |
| `trailers` | trailer 字段。HTTP/1 只在 `chunked = true` 时发送 |
| `chunked` | 仅 HTTP/1：以 chunked 传输编码发送正文；收到的响应中表示它是否以分块方式到达 |
| `representation_length` | 用于 `HEAD` 的应答或 304 响应：`body` 为空时要声明的所选表示的 `Content-Length`。供反向代理使用；携带正文的响应忽略它 |
| `handoff` | 仅 HTTP/3，用于 [`http3::serve_until_handoff`](../http3/README.zh.md#一次请求后的应用裸流)：缓冲处理器返回的 2xx 响应设置它时，连接在该响应得到确认后切换到应用协议。其他状态、其他服务器和收到的响应都忽略它 |
| `shared_body` | 可选的只读正文，适用于返回完整响应的服务端处理函数。非空的 `body` 优先，客户端收到的正文仍在 `body` 中 |
| `body_view()` | 返回实际发送的字节视图，借用响应中的存储 |
| `take_body()` | 取出可修改的正文并清空两个字段。独占的字符串会移动，共享的内容会复制 |

共享内容在发送期间必须保持不变。HTTP/1、HTTP/2 和 HTTP/3 会让它存活到传输不再需要这些字节。
流式处理函数调用 `writer.start()` 时只传响应头，正文仍由 `writer.write()` 发送。

`header(name)` 的行为与 `request` 相同。

**Content-Type。** `content_type` 作为 `Content-Type` 字段发送；空字符串表示不发送，任何服务器都不会在 204 响应上发送它。所有客户端都把收到的 `Content-Type` 放在 `content_type` 中（对端没有发送时为空），而不会放进 `headers`。服务器发送的响应若在 `headers` 中带有 `Content-Type` 字段，它会取代 `content_type`，HTTP/1、HTTP/2 和 HTTP/3 都是如此：服务器恰好发送一个 `Content-Type`，即第一个这样的字段（其值为空则不发送）。默认值适合 `text`；`html` 和 `json` 会设置各自的值。

**Date。** 所有服务器都为每个最终响应添加 `Date` 字段（[RFC 9110 第 6.6.1 节](https://www.rfc-editor.org/rfc/rfc9110#section-6.6.1)），每个线程每秒格式化一次。`headers` 中若有 `Date` 字段，则发送它（有多个时取第一个）。建立隧道的响应（101、CONNECT 的 2xx）和信息性响应不带 `Date`。

标为“仅 HTTP/1”的字段会被 HTTP/2 和 HTTP/3 忽略，因为它们没有逐消息的连接级分帧。各协议写出和读取这些字段时的规则见各自的页面。

### `handler_failure` 和 `handler_error_callback`

```cpp
struct handler_failure
{
    std::exception_ptr error;
    std::string_view method;
    std::string_view target;
    bool response_started = false;
};
using handler_error_callback = std::function<std::optional<response>(const handler_failure&)>;
```

给 HTTP/1、HTTP/2 或 HTTP/3 的 `server_options::on_error` 赋值，或通过 `app::on_error` 统一设置。
缓冲或流式处理函数抛出异常后，工作线程会同步调用一次回调。仅在设置了回调时才保留原始方法和目标，
两个视图只在回调期间有效。可保存 `error` 供后续诊断。连接断开和取消不会触发回调。

最终响应开始前可以返回替代响应。返回 `std::nullopt` 或回调自身抛错时，服务器沿用默认错误处理，
客户端不会看到异常内容。响应头交给协议层后，`response_started` 为真，返回值会被忽略。
HTTP/1 关闭连接，HTTP/2 和 HTTP/3 重置受影响的流。

### `response_head_handler` 与 `streamed_response_handler`

```cpp
using response_head_handler = std::function<task<void>(const response&)>;
using streamed_response_handler = std::function<task<void>(const response&, body_reader&)>;
```

客户端回调。`response_head_handler` 在最终响应之前接收一个信息性（1xx）响应头。`streamed_response_handler` 接收最终响应头（其 `body` 为空），并在返回前从 `body_reader` 读取正文。

### `protocol_error` 与 `request_refused`

```cpp
class protocol_error : public std::system_error
{
public:
    explicit protocol_error(const std::string& message);
    protocol_error(std::errc code, const std::string& message);
};

class request_refused : public protocol_error
{
public:
    using protocol_error::protocol_error;
};
```

`protocol_error` 报告对端违反了 HTTP 或使请求失败：消息格式错误、被截断、被拒绝，或超出所配置的限制。客户端会抛出它，流式处理器的正文读取端也会抛出它。它的错误码与 `std::errc::protocol_error` 比较相等；对端超出大小或数量限制时则与 `std::errc::message_size` 比较相等。单个流的失败可能不影响其所在多路复用连接的可用性：在 HTTP/2 和 HTTP/3 上，它通常只结束那一个请求。传输层失败（包括取消）是普通的 `std::system_error`，因此应先捕获 `protocol_error`，再捕获 `std::system_error`。`what()` 带有 `std::system_error` 的后缀（如 `": Protocol error"`），比较消息时请用 `starts_with` 或 `find`，不要判等。

`request_refused` 表示对端拒绝了一个它没有处理的请求（HTTP/2 的 `REFUSED_STREAM`、HTTP/3 的 `H3_REQUEST_REJECTED`，或 GOAWAY 之后的流），或者连接在请求提交前已被淘汰。调用方可以重放该请求。

### `handler`

```cpp
class handler
{
public:
    handler() noexcept = default;
    template <class Function>
    handler(Function&& function);

    task<response> operator()(request incoming) const;
    explicit operator bool() const noexcept;
};
```

HTTP/1、HTTP/2 和 HTTP/3 的服务器处理器。转换构造函数接受：

- 接收 `request`（或不接收参数）并返回 `response` 或 `task<response>` 的可调用对象，即缓冲式处理器，它接收完整请求并返回完整响应；
- 流式可调用对象 `task<void>(request, body_reader&, body_writer&)`，服务器在解码出请求头后立即运行它，此时请求头的 `body` 为空；
- [`router`](router.zh.md)，其中的流式路由保持流式；
- 带有 `const` 成员 `as_handler()`（返回 `handler`）的服务，例如 [`gateway::reverse_proxy`](../gateway/README.zh.md#reverse_proxy)；构造时调用该成员。

其他类型无法通过编译。[`make_handler(f)`](router.zh.md#make_handler) 与 `handler(f)` 相同。

`operator()` 在完整请求上运行处理器，异常保存在返回的 task 中。以这种方式调用流式处理器时，它在已缓冲的正文上运行，其响应被收集起来。默认构造的处理器为空：`operator bool` 为 false，调用它会使返回的 task 以 `std::logic_error` 失败。

处理器的各个副本共享同一个可调用对象，也就共享它持有的任何状态。服务器把处理器复制到每个连接中；已开始的调用会使可调用对象保持存活，即使所有处理器副本都已销毁。服务器通过处理器本身找到流式路由，因此直接传入的路由器、或装在处理器中的路由器，都保留其流式路由。包装另一个处理器的 lambda（例如用于记录日志）是缓冲式处理器：经过它的请求和响应都会被缓冲，即使被包装的处理器是流式的。

### `body_reader`

```cpp
class body_reader
{
public:
    body_reader(const body_reader&) = delete;
    body_reader& operator=(const body_reader&) = delete;

    task<std::string> read();
    const header_map& trailers() const noexcept;
    void abandon();
    std::optional<std::size_t> buffered_limit() const noexcept;
};
```

流式处理器的请求正文，或 `request_stream` 的响应正文。只有库能构造它；处理器以引用方式接收，它在处理器（或接收回调）返回前有效。同一时间只能有一个 `read()` 在进行。

- `read()` 返回下一个拥有所有权的非空数据块，正文结束时返回空字符串。对端失败或正文超出限制时抛出 `http::protocol_error`（超出限制时为 `message_size`）；传输层失败抛出 `std::system_error`。
- `trailers()` 保存 trailer 字段；`read()` 返回正文结束之后它才完整。
- `abandon()`：取消并等待一个 `read()` 结束后调用，让服务器完成响应并丢弃未读的请求正文。若仍有剩余输入，HTTP/1 随后关闭连接；其他传输可以忽略它。
- `buffered_limit()` 是服务器为收集整个正文的处理器设定的限制，没有限制时为空。

### `body_writer`

```cpp
class body_writer
{
public:
    body_writer(const body_writer&) = delete;
    body_writer& operator=(const body_writer&) = delete;

    task<void> inform(response head) const;
    task<void> start(response head, std::optional<std::size_t> length = {}) const;
    task<void> write(std::string_view bytes) const;
    task<tunnel> accept_tunnel(response head = {}) const;
    task<datagram_tunnel> accept_datagrams(response head = {}) const;
    task<tunnel> takeover() const;
    task<tunnel> accept_tunnel(response head, tunnel_ownership ownership) const;
    task<tunnel> takeover(tunnel_ownership ownership) const;
    task<void> finish(header_map trailers = {}) const;
};
```

流式处理器的响应。只有库能构造它；它在处理器返回前有效。处理器返回时由服务器完成消息。服务器无法执行的调用会使返回的 task 以 `std::logic_error` 失败；特别是，通过 `handler::operator()` 调用的流式处理器不能使用 `inform`、`accept_tunnel`、`accept_datagrams`、`takeover` 或 `finish`。

- `inform(head)` 在最终响应之前发送不带正文的 1xx 响应头，例如 103 Early Hints。每次交换最多八个。101 请用 `accept_tunnel`。
- `start(head, length)` 发送一次最终响应头。响应头的 `body` 和 `trailers` 必须为空。`length` 声明正文大小；为空时以流式发送（HTTP/1.1 上用 chunked，HTTP/1.0 上以关闭连接作为结束）。
- `write(bytes)` 发送下一段正文；`bytes` 必须保持有效，直到 task 完成。
- `accept_tunnel(head)` 以 2xx 响应接受 CONNECT，或以 101 响应接受 HTTP/1 Upgrade，并返回 [`tunnel`](#tunnel)。须在开始响应前调用；在 HTTP/1 上，先读完带分帧的请求正文。
- `accept_datagrams(head)` 接受携带 HTTP Datagram 的扩展 CONNECT 或 Upgrade，声明 Capsule Protocol，并返回 [`datagram_tunnel`](#datagram_tunnel)。
- `takeover()` 在 HTTP/1 请求头之后立即接管连接；服务器已缓冲的字节成为隧道最先读到的输入。
- `accept_tunnel(head, ownership)` 和 `takeover(ownership)` 的作用相同，但可选择 [`tunnel_ownership`](#tunnel_ownership)。单参数形式为 `borrowed`。`owned` 隧道需要 HTTP/1 连接；在 HTTP/2 和 HTTP/3 上（它们的隧道是共享连接中的流）以及直接调用的处理器中，task 以 `std::logic_error` 失败，且不发送任何内容。
- `finish(trailers)` 在最后的数据之后以 trailer 结束流式响应。HTTP/1 只在带正文的 chunked 响应上发送 trailer。

每个端点同一时间支持一个未完成的操作；处理器可以交替读写。各协议的分帧与背压见[路由页](router.zh.md#边读请求边写响应)。

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

#include <cctype>

// Echoes the request body in upper case, one chunk at a time.
pace::task<void> shout(pace::http::request, pace::http::body_reader& reader, pace::http::body_writer& writer)
{
    co_await writer.start({.status = 200, .content_type = "text/plain"});
    for (;;)
    {
        auto chunk = co_await reader.read();
        if (chunk.empty()) // The end of the body.
        {
            break;
        }
        for (auto& c : chunk)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        co_await writer.write(chunk);
    }
}

int main()
{
    pace::http::handler handle = shout; // Pass it to any serve() function; here it is called directly.
    auto reply = pace::run(handle(pace::http::request{.method = "POST", .target = "/", .body = "hello"}));
    return reply.body == "HELLO" ? 0 : 1;
}
```

### `tunnel_ownership`

```cpp
enum class tunnel_ownership { borrowed, owned };
```

来自 `body_writer::accept_tunnel` 或 `takeover` 的隧道持有什么。

- `borrowed`：隧道引用服务器保留的连接，在处理器返回前有效，因此处理器要等待整个隧道会话结束。适用于 HTTP/1、HTTP/2 和 HTTP/3。
- `owned`：仅 HTTP/1。隧道取得传输（TCP 或 TLS）以及服务器在请求头之后已读入的字节。处理器返回时，服务器的连接 task 结束但不关闭传输；隧道在应用关闭或销毁它之前一直可用。此后连接完全属于应用：不再计入监听器的 `max_connections`，优雅停止不会排空它，取消服务器也不会关闭它，服务器的各项超时也不再适用。处理器返回之前，隧道与处理器同命运，强制停止仍会取消处理器。

与所有套接字一样，owned 隧道留在取得它的处理器所在的 context 上：请在该 context 上用 `tunnel.context().spawn(…)` 运行其会话，而不要放进另一个 context 的 `task_group`（从其他 context 向任务组 spawn 会抛出 `std::logic_error`）。在 context 上 spawn 的 task 是根 task：它一直运行到结束或 context 停止，停止 context 会取消它。`http::app::serve` 在调用方的 context 上运行处理器，因此其隧道比 `app.stop()` 活得更久；`http::app::run` 在它创建的工作 context 上运行处理器，因此在停止结束、`run` 停止工作 context 时这些隧道被取消，并随之销毁。根 task 抛出取消以外的异常会停止其 context，所以会话要捕获它不预期的异常。

销毁或关闭隧道是中止式的：在 TLS 上，未调用 `shutdown_write()` 就丢弃隧道，连接结束时不会发送 `close_notify` 警报。

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

#include <system_error>

// The session of a CONNECT, after its handler has returned.
pace::task<void> relay_later(pace::http::tunnel client)
{
    try
    {
        co_await pace::write(client, "hello\n");
        co_await client.shutdown_write();
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the client went away or the context stopped
    {
    }
}

// A streaming CONNECT handler that hands the client's connection to a task of its own and returns.
pace::task<void> open_session(
    pace::http::request incoming,
    pace::http::body_reader&,
    pace::http::body_writer& writer
)
{
    if (incoming.form != pace::http::target_form::authority)
    {
        co_await writer.start(pace::http::text("not a CONNECT\n", 400));
        co_return;
    }
    auto client = co_await writer.accept_tunnel({.status = 200}, pace::http::tunnel_ownership::owned);
    auto& context = client.context();
    context.spawn(relay_later(std::move(client)));
}

int main()
{
    pace::http::router routes;
    routes.add("CONNECT", "/", open_session); // Pass routes to http1::serve or an http::app.
    return 0;
}
```

### `request_stream`

```cpp
struct request_stream
{
    std::function<task<std::string>()> upload;
    streamed_response_handler receive;
    std::optional<std::size_t> content_length;
    std::function<header_map()> trailers{};
    response_head_handler informational{};
};
```

一个上传请求正文、分段读取响应的请求，传给 [HTTP/1](../http1/client.zh.md)、[HTTP/2](../http2/README.zh.md) 或 [HTTP/3](../http3/README.zh.md) 连接的 `request()`。回调运行在连接的 context 上，`upload` 与 `receive` 可以并发运行。

| 成员 | 含义 |
|:--|:--|
| `upload` | 返回请求正文的下一个数据块；空块表示结束 |
| `receive` | 接收最终响应头并读取其正文 |
| `content_length` | 上传的声明长度，作为 `Content-Length` 发送；为空时不发送。实际上传短于它时以 `std::invalid_argument` 失败 |
| `trailers` | 上传结束后调用一次，取得请求 trailer |
| `informational` | 在 `receive` 之前按线上顺序接收信息性响应头 |

### `tunnel`

```cpp
class tunnel
{
public:
    template <byte_stream Stream>
    static tunnel borrow(Stream& stream);
    template <byte_stream Stream>
    static tunnel own(Stream stream);

    tunnel(tunnel&& other) noexcept;
    tunnel& operator=(tunnel&& other) noexcept;

    io_context& context() const noexcept;
    task<std::size_t> read_some(std::span<std::byte> bytes);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    bool is_open() const noexcept;
    void close() noexcept;
};
```

满足 [`pace::byte_stream`](../net/README.zh.md#byte_stream) 的全双工字节流：已接受或已打开的 CONNECT、HTTP/1 Upgrade，或被接管的连接。同一时间可以各有一个读和一个写在进行。

- 来自连接的 `open_tunnel`，或来自 `owned` 方式的 `accept_tunnel`、`takeover` 的隧道拥有或共享它所需的一切。`borrowed` 方式的隧道在其处理器返回前有效。`tunnel::own(stream)` 取得一个空闲字节流的所有权，该流必须支持并发的读和写。
- `tunnel::borrow(stream)` 只引用 `stream`，后者必须比隧道活得更久。
- `shutdown_write()` 结束发送方向；另一方向仍可读。
- `close()` 是中止式且幂等的：它关闭底层流，不做优雅关闭。
- 只能在空闲时移动隧道。被移出的隧道处于关闭状态：`is_open()` 为 false。

### `datagram_tunnel`

```cpp
class datagram_tunnel
{
public:
    explicit datagram_tunnel(tunnel stream);
    datagram_tunnel(datagram_tunnel&&) noexcept;
    datagram_tunnel& operator=(datagram_tunnel&&) noexcept;

    task<bool> send(std::span<const std::byte> bytes);
    task<std::optional<std::vector<std::byte>>> receive();
    std::size_t max_payload_size() const;
    bool uses_quic_datagrams() const;
    std::uint64_t dropped_incoming() const noexcept;
    io_context& context() const noexcept;
    void close() noexcept;
};
```

携带 [RFC 9297](https://www.rfc-editor.org/rfc/rfc9297) HTTP Datagram 的扩展 CONNECT 或 Upgrade，经由 QUIC DATAGRAM 帧或 Capsule Protocol 传输。它来自 `body_writer::accept_datagrams()` 或连接的 `open_datagrams()`；构造函数在已经协商好的字节隧道上运行 Capsule Protocol。同一时间可以各有一个 `receive()` 和一个 `send()` 在进行。

HTTP Datagram 是不可靠的：与 UDP 一样，数据报可能在途中丢失；PACE 宁可在本地丢弃，也不会无限制地排队。

- `send(bytes)` 发送一个数据报；`bytes` 必须保持有效，直到 task 完成。数据报在本地被丢弃时返回 `false`：QUIC 发送队列已满，或者（在 Capsule Protocol 上）另一个发送仍在写出。返回 `true` 并不表示对端已收到。负载超过 `max_payload_size()` 时抛出带 `std::errc::message_size` 的 `std::system_error`，隧道结束后发送则抛出带 `std::errc::connection_aborted` 的 `std::system_error`。
- `receive()` 返回下一个数据报；有值但为空的 vector 表示空数据报，`std::nullopt` 表示隧道结束。最多 16 个收到的数据报等待 `receive()`，之后到达的会被丢弃。
- `dropped_incoming()` 统计因已有 16 个数据报在等待而被丢弃的接收数据报。
- `max_payload_size()` 是 `send()` 当前接受的最大负载；它会随 QUIC 路径变化。
- `uses_quic_datagrams()` 表示数据报是否经由 QUIC DATAGRAM 帧而非 capsule 传输。

## 函数

### `text`, `html`, `json`

```cpp
inline response text(std::string body, unsigned status = 200);
inline response html(std::string body, unsigned status = 200);
inline response json(std::string body, unsigned status = 200);
```

返回拥有 `body` 的 `response`，带给定状态码，内容类型分别为 `text/plain; charset=utf-8`、`text/html; charset=utf-8` 或 `application/json`。它们不做任何转义、序列化或校验：`json` 接收的是已经是 JSON 的文本。其余字段保持默认值，可以在结果上修改。

### URL、查询参数与 Cookie

`<pace/http.hpp>` 包含 `<pace/http/url.hpp>`。

```cpp
std::string percent_encode(std::string_view text);
std::optional<std::string> percent_decode(std::string_view text);
std::optional<query_params> parse_query(std::string_view text, std::size_t max_fields = 1000);
std::optional<std::string_view> cookie(const header_map& headers, std::string_view name) noexcept;
std::string to_string(const set_cookie& value);
std::optional<url> url::parse(std::string_view text);
```

`percent_encode` 保留 ASCII 字母、数字和 `-._~`，将其余字节编码为 `%HH`。`percent_decode` 原样保留 `+`，遇到无效转义时返回 `std::nullopt`。

`parse_query` 接受不含 `?` 的查询串或 `application/x-www-form-urlencoded` 正文。它先按 `&` 和首个 `=` 分隔，再解码，此时 `+` 表示空格。空字段会跳过，只有名字时值为空。转义无效或字段超限时返回 `std::nullopt`。`query_params` 按顺序持有全部键值对，包括重复项，支持遍历、`size()`、`empty()` 及不检查边界的下标访问。`get(name)` 区分大小写，借用第一个同名值，未找到时返回 `std::nullopt`。

`cookie` 在全部 `Cookie` 字段中按区分大小写的名字查找首个匹配项，借用去掉两侧双引号的原始值，不做解码。缺失或匹配项格式无效时返回 `std::nullopt`。
每个 `set_cookie` 用 `headers.append("Set-Cookie", to_string(value))` 单独追加。`name` 必须是 token，`value` 可用除双引号、逗号、分号和反斜线以外的可见 ASCII 字符。`path` 采用相同字符集且以 `/` 开头，`domain` 为主机域名。路径和域名留空时省略。可选的 `max_age` 以秒为单位，负值按零处理。`secure` 和 `http_only` 默认为假。可选的 `same_site` 取 `cookie_same_site::strict`、`lax` 或 `none`。字段无效或选择 `none` 却未启用 `secure` 会抛出 `std::invalid_argument`。

`url::parse` 接受不含用户信息的 HTTP、HTTPS、WS、WSS 绝对 URL，不查询 DNS。结果独立持有小写的 `scheme`、原始 `authority`、去除方括号的 `host`、实际 `port`（默认 80 或 443）和保留查询串且以 `/` 开头的原始 `target`。HTTP 片段会被省略，含片段的 WebSocket URL 或无效 URL 返回 `std::nullopt`。HTTP 客户端仍只接受 HTTP 和 HTTPS。

### `basic_credentials`, `parse_basic_authorization`, `basic_authorization`

```cpp
struct basic_credentials
{
    std::string username{};
    std::string password{};

    [[nodiscard]] bool matches(std::string_view expected_username, std::string_view expected_password) const noexcept;
};

[[nodiscard]] std::optional<basic_credentials> parse_basic_authorization(std::string_view value);
[[nodiscard]] std::string basic_authorization(std::string_view username, std::string_view password);
```

HTTP Basic 认证（RFC 7617），`Authorization` 和 `Proxy-Authorization` 字段都适用。

`parse_basic_authorization(value)` 解析字段值：任意大小写的方案名 `Basic`、一个或多个空格，以及用标准字母表编码的 `username:password` 的 base64（有无填充均可）。它在第一个冒号处拆分，所以密码可以包含冒号。方案不同或值格式错误时返回空：没有冒号、base64 无效（见 [`base64::decode`](../runtime/README.zh.md#base64encode-base64decode)）、多于一个 token 或带参数，或解码后的文本含控制字符。值两端的空格和制表符会被忽略。它不会因错误输入抛出异常。

`matches(expected_username, expected_password)` 用账户检查解析出的凭据。它每次都比较两个字段，耗时只取决于长度而不取决于内容，因此客户端无法通过响应时间逐字节试出密码；`==` 则在第一个不同处就停止。`Basic Og==` 即 `:` 的编码，解析结果是空用户名和空密码，因此会匹配空账户：切勿与未配置的账户比较。

`basic_authorization(username, password)` 构造这样的值：`Basic ` 加 `username:password` 的 base64。字节按原样发送；RFC 7617 建议使用 UTF-8。用户名含 `:`，或任一部分含控制字符时抛出 `std::invalid_argument`，因为接收方无法还原它们。

```cpp
#include <pace/http.hpp>
#include <pace/http1.hpp>

// Admission that answers 407 unless the client sent the proxy's account.
pace::http1::admission require_account(const pace::http1::request_head& head)
{
    const auto login = pace::http::parse_basic_authorization(head.header("Proxy-Authorization"));
    if (login && login->matches("user", "secret"))
    {
        return pace::http1::admission::accept();
    }
    pace::http::response challenge{.status = 407, .body = {}, .content_type = {}};
    challenge.headers.push_back({"Proxy-Authenticate", "Basic realm=\"proxy\""});
    return pace::http1::admission::reject(std::move(challenge));
}

int main()
{
    pace::http1::server_options options;
    options.admit = require_account;
    return pace::http::basic_authorization("user", "secret") == "Basic dXNlcjpzZWNyZXQ=" ? 0 : 1;
}
```

[`http1::serve_proxy`](../http1/forward-proxy.zh.md) 以同样的方式为整个正向代理检查 `Proxy-Authorization`。

路由函数 `make_handler` 与 `router` 见[路由页](router.zh.md)。

## 错误

本页的消息类型和辅助函数除 `std::bad_alloc` 外不抛出异常，`basic_authorization` 如上所述除外。其他失败：

| 情况 | 异常 |
|:--|:--|
| 对端消息格式错误、被截断、被拒绝或超出限制 | `http::protocol_error`（未处理的请求为 `request_refused`）；错误码为 `protocol_error` 或 `message_size` |
| 传输层失败、取消 | `std::system_error` |
| 调用空的 `handler` | `std::logic_error`，来自返回的 task |
| 服务器无法执行的 `body_writer` 调用，例如在 HTTP/2 或 HTTP/3 上请求 `owned` 隧道 | `std::logic_error`，来自返回的 task |
| 服务器响应的 `content_type` 无效，或 `headers` 中有分帧字段 | 服务器内部的 `std::invalid_argument`，服务器应答 500 |
| `datagram_tunnel::send` 超过 `max_payload_size()` | 带 `std::errc::message_size` 的 `std::system_error` |
| 隧道结束后调用 `datagram_tunnel::send` | 带 `std::errc::connection_aborted` 的 `std::system_error` |

各服务器如何处理处理器抛出的异常见对应协议的页面；尚未发送响应头时，所有服务器都应答 500。

## 线程与并发

`request` 和 `response` 是普通值，没有线程亲和性。服务器把 `handler` 复制到每个连接中，这些副本可能同时运行在不同的工作线程上。它们共享同一个可调用对象，因此该对象持有或捕获的状态必须由应用自行同步。

`body_reader`、`body_writer`、`tunnel` 和 `datagram_tunnel` 属于它们所在连接的 context，只能在该 context 上使用。

## 生命周期与所有权

消息的每个成员都拥有自己的数据。`header()` 返回的视图借用消息内部的存储。处理器按值接收请求，在整个协程期间拥有它，可以随意移出其内容。`request::connection` 共享连接的元数据，只要请求持有它就一直有效。

`body_reader` 和 `body_writer` 在接收它们的处理器返回前有效，不要在此之后保留。来自 `borrow()` 的 `tunnel` 不得比它的流活得更久，来自 `borrowed` 方式的 `accept_tunnel` 或 `takeover` 的隧道不得比它的处理器活得更久；其他隧道拥有或共享所需的一切。连接的 `open_tunnel()` 要求连接保持打开，直到隧道关闭。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `response::status` | 200 |
| `response::content_type` | `text/plain; charset=utf-8` |
| `response::version` | 空（不是收到的） |
| `request::keep_alive` | `true` |
| `request::form` | `target_form::origin` |
| `request::chunked`、`request::early_data`、`response::chunked`、`response::close` | `false` |
| 每次交换的信息性响应头（`body_writer::inform`） | 8 |
| 等待 `datagram_tunnel::receive()` 的接收数据报 | 16 |

接收消息的大小限制属于各协议：HTTP/1 为 `http1::limits`，另有 `http2::limits` 和 `http3::limits`。

## 参见

- [路由](router.zh.md)与 [URL 客户端](clients.zh.md)
- [HTTP/1](../http1/README.zh.md)、[HTTP/2](../http2/README.zh.md)、[HTTP/3](../http3/README.zh.md)
- [网关服务](../gateway/README.zh.md)
- 教程：[HTTP 客户端](../../tutorial/02-http-client.zh.md)、[HTTP 服务器](../../tutorial/03-http-server.zh.md)
- [HTTP 实用做法](../../guides/http-recipes.zh.md)、[CONNECT-UDP](../../guides/connect-udp.zh.md)
