<!-- source-hash: 5e39621bbd75 -->
# HTTP URL 客户端

[English](clients.md) · [HTTP](README.zh.md)

## 概述

URL 调用接收绝对 URL 并返回拥有数据的响应。`http::get`、`http::post`、`http::fetch` 及其 `async_` 形式是统一客户端的调用：包含 `<pace/http_client.hpp>`（或导入 `pace.http_client`）。只要构建中有统一客户端（`http_client = true`，默认开启，且至少启用一个 HTTP 版本），它们的声明和含义就完全相同。不带协议参数时使用 `pool_options{}.version`：构建了 HTTP/1.1 时用 HTTP/1.1（同时构建了 HTTP/2 时，在 `https://` 上通过 ALPN 提供 HTTP/2），否则用 HTTP/2，再否则用 HTTP/3。要自己选择版本，就把 `http::protocol` 作为第一个参数传入。各协议命名空间有同名的调用，它们还接受该版本的 `limits` 和 `client_options`，并有接受 `tls::config` 的形式。

| 头文件 | 命名空间 | 包 config |
|:--|:--|:--|
| `<pace/http_client.hpp>`（内容在 `<pace/http_client/client.hpp>`） | `pace::http` | `http_client`（默认开启）及一个 HTTP 版本 |
| `<pace/http1.hpp>` | `pace::http1` | `http1`（默认开启） |
| `<pace/http2.hpp>` | `pace::http2` | `http2 = true` |
| `<pace/http3.hpp>` | `pace::http3` | `http3 = true` |

HTTP/1 和 HTTP/2 使用 `https://` 需要 `tls = true`（HTTP/3 总是使用 QUIC 自带的 TLS），URL 中使用主机名需要 `dns = true`。数字 IPv4 或 IPv6 地址可以省去 DNS 查找。

| 操作 | 直接调用，阻塞当前线程 | 协程调用，在运行中的 context 上 |
|:--|:--|:--|
| GET | `get(url)` | `co_await async_get(url)` |
| POST | `post(url, body, content_type)` | `co_await async_post(url, body, content_type)` |
| 任意请求 | `fetch(url, request)` | `co_await async_fetch(url, request)` |

这些一次性调用每次都打开自己的连接，发送一个请求，读取一个响应，然后关闭连接。不跟随重定向，不重试，不保存 Cookie，不解压，调用之间也不复用连接。要在多次调用之间复用连接，请使用 [`http::client`](#client)。所有 URL 调用和 `http::client` 都缓冲完整的请求正文和响应正文；流式正文、CONNECT 隧道或 HTTP Datagram 请使用各版本的连接：HTTP/1 的 [`http1::connection`](../http1/client.zh.md)，或 [HTTP/2](../http2/README.zh.md)、[HTTP/3](../http3/README.zh.md) 的 `connection` 及其 `request()`、`open_tunnel()` 或 `open_datagrams()`。

## 概要

```cpp
#include <pace/http_client.hpp>

#include <iostream>

pace::task<void> report(std::string url)
{
    auto reply = co_await pace::http::async_get(std::move(url));
    std::cout << reply.status << ' ' << reply.body.size() << " bytes\n";
}

int main()
{
    // Direct call: its own context and connection, 30-second total deadline by default.
    auto reply = pace::http::get("http://127.0.0.1:8080/health");
    std::cout << reply.status << '\n';

    // Coroutine call: runs on the current context and inherits its cancellation and deadline.
    pace::run([] { return report("http://127.0.0.1:8080/health"); });
}
```

## 按源复用连接

### `client`

```cpp
class client
{
public:
    explicit client(io_context& io, pool_options options = {});
    ~client();
    client(client&& other) noexcept;
    client& operator=(client&& other) noexcept;

    void notify_network_change(); // HTTP/3 builds

    task<response> fetch(std::string url, request outgoing);
    task<response> get(std::string url);
    task<response> post(std::string url, std::string body, std::string content_type = "application/octet-stream");

    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
};
```

按源共享的、属于单个 context 的连接池。包含 `<pace/http_client.hpp>` 或导入 `pace.http_client`；启用任一 HTTP 协议即可使用客户端。在一个 context 上（或为它）构造 `http::client pool(io, options)`。客户端复制 `options`，并拥有其中的 TLS、QUIC、代理和 DNS 设置。选项无效时构造函数抛出 `std::invalid_argument`，`version` 是构建中没有的版本时抛出带 `std::errc::not_supported` 的 `std::system_error`。

`fetch(url, request)`、`get(url)` 和 `post(url, body, content_type)` 返回 task。调用在完成前借用客户端及其 context。URL 提供 scheme、authority 和目标；即使复用连接，每个请求也使用自己 URL 中的 authority 原文。结果拥有自己的头字段、尾字段和正文。在其他 context 上调用或在 `close()` 之后调用会以 `std::logic_error` 失败。

`close()` 立即关闭所有池化连接，并使进行中的调用失败；它是幂等的，必须在所属 context 上运行。析构函数同样会关闭客户端。`close()` 之后以及被移出的客户端上，`is_open()` 为 false。只能在没有调用进行时移动客户端；被移出的客户端只能销毁、被赋值，或调用 `is_open()` 和 `close()`。

客户端缓冲正文。它没有流式、隧道或数据报调用；这些请使用各版本的连接。

### `pool_options`

```cpp
enum class protocol { http1, http2, http3 };
enum class upgrade_policy { none, http2, http3, any };

struct pool_options
{
    protocol version = /* http1 if built, else http2, else http3 */;
    upgrade_policy upgrades = upgrade_policy::any;
    // With HTTP/1:
    http1::limits h1{};
    http1::client_close_policy h1_close_policy = http1::client_close_policy::no_wait;
    std::chrono::milliseconds h1_close_linger{100};
    // With HTTP/2:
    http2::limits h2{};
    // With HTTP/3:
    http3::limits h3{};

    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);
    std::size_t max_idle_connections = 16;
    // With TLS:
    std::optional<pace::tls::config> tls{};
    // With HTTP/3:
    std::optional<pace::tls::config> http3_tls{};
    quic::transport_options http3_transport{};
    std::chrono::milliseconds http3_race_delay{250};
    std::chrono::milliseconds http3_retry_delay{30000};
    // With the proxy module:
    std::optional<proxy::chain> proxy{};
    bool use_environment_proxy = false;
    // With DNS:
    pace::dns::resolver_options dns{};
};
```

构建中缺少的功能对应的成员不存在，使用它们会编译失败；其余成员的顺序固定。在构造客户端之前设置好选项。

| 成员 | 含义 |
|:--|:--|
| `version` | 起始使用的版本。默认值取决于构建：构建了 HTTP/1.1 时为 HTTP/1.1，否则为 HTTP/2，再否则为 HTTP/3 |
| `upgrades` | 客户端可为 `https://` 源自行切换到的较新版本：`http2`（连接池使用 HTTP/1.1 时经 ALPN）、`http3`（经 Alt-Svc 或 DNS HTTPS 记录）、`any`（两者都可，默认）或 `none`（始终使用 `version`） |
| `h1`、`h2`、`h3` | 各版本的接收限制 |
| `h1_close_policy`、`h1_close_linger` | HTTP/1 连接在结束它的响应之后如何关闭，以及优雅关闭策略的非负等待时间；见 [`client_options`](../http1/client.zh.md) |
| `idle_timeout` | 连接连续空闲这么久后停用。为空时空闲连接一直保留到客户端关闭。设置的值必须为正 |
| `max_idle_connections` | 本客户端在所有源合计最多保留的空闲连接数；为零时不保留 |
| `tls` | 基于 TCP 的 `https://` 的 TLS 配置（信任、验证、客户端证书）；为空时使用系统信任 |
| `http3_tls` | HTTP/3 的 TLS 配置，包括信任和可选的 ECH；为空时使用 `tls` 或系统信任 |
| `http3_transport` | 直连、自动升级和经代理的 HTTP/3 连接的 QUIC 设置 |
| `http3_race_delay`、`http3_retry_delay` | HTTP/3 建连时启动 TCP 之前的延迟，以及 HTTP/3 失败后的初始退避时间；见[下文](#http3-发现与回退) |
| `proxy` | 显式路由，包括表示直连的空链；优先于环境变量。客户端保留自己的副本 |
| `use_environment_proxy` | `proxy` 为空时，为每个源查看 `HTTP_PROXY`、`HTTPS_PROXY`、`ALL_PROXY` 和 `NO_PROXY` |
| `dns` | 源站解析和服务发现所用的解析器设置 |

当同时启用 HTTP/1、HTTP/2 和 TLS 时，使用 `http1` 版本的 HTTPS 连接通过 ALPN 提供 `h2` 和 `http/1.1`，除非 `upgrades` 为 `none` 或 `http3`。选中 `h2` 后，同一源的连接池在该连接上启用多路复用，并使用 `h2` 的上限。协商结果为 HTTP/1.1 或未选中 ALPN 时继续使用 HTTP/1。选中 HTTP/1 时，尚未提交的排队请求会重新分配到其他连接。明文 URL 直接使用所选版本。

连接池按 scheme、规范化的主机和有效端口分组。每条 HTTP/1 连接同时处理一个请求。HTTP/2 和 HTTP/3 可在同一连接上开多条流，即使先前的响应尚未返回。达到流数或累计请求数上限时，新调用可另开连接。HTTP/1 对端在连接空闲时发送未经请求的数据或关闭连接，连接池会停用该连接。最终响应之后收到多余字节也会停用连接。

收到正常的 GOAWAY 后，连接池停止向该 HTTP/2 或 HTTP/3 连接分配新工作，并允许对端已接受的流完成。取消已提交的 HTTP/2 或 HTTP/3 调用会重置对应的流并释放其名额。

每次连接转为空闲时检查 `max_idle_connections`，优先关闭空闲最久的连接。

单次请求可显式传入协议，例如 `http::get(http::protocol::http2, url)`。`post`、`fetch` 及其 `async_` 形式也支持这一参数。阻塞调用的默认总截止时间为 30 秒。

### 客户端会重试什么

客户端对一个请求最多重试一次，且仅当请求未被处理或可以安全重复时：

- 仍在排队、尚未提交给协议的调用，在其连接收到 GOAWAY 或被停用时转到新连接，因为请求还没有发送。
- 对端通过 HTTP/2 的 `REFUSED_STREAM` 或 HTTP/3 的 `H3_REQUEST_REJECTED` 明确表示未处理而拒绝的缓冲请求。
- 在 HTTP/1 上，复用连接在收到任何响应字节之前失败时的幂等请求，直连和代理连接都适用。
- 升级后的 HTTP/3 连接失败时，经 TCP 重试尚未发送的请求，以及已提交但其流未收到任何响应字节的幂等请求。
- Alt-Svc 或 DNS 发现的 HTTP/3 端点以 421 应答的幂等请求，经原始源的默认路径重试。

其他情况都不重试。可能已经到达服务器的非幂等请求会带着错误失败。再次被拒绝的请求、或已提交后在 GOAWAY 期间被拒绝的请求，以 `http::request_refused` 报告。重定向以及所有 4xx 和 5xx 状态都作为响应返回。一次性 URL 调用从不重试。

### HTTP/3 发现与回退

同时启用 `http3 = true` 和 `tls = true`，且 `upgrades` 为 `http3` 或 `any` 时，连接池可将使用任一 TCP 协议的直连 HTTPS 请求升级到 HTTP/3。通过认证的应答可用 `Alt-Svc` 通告 HTTP/3 替代服务，例如 `h3=":8443"; ma=600; persist=1`。下次请求可使用该 UDP 端口。替代服务也可指定其他主机。证书验证、TLS 服务器名称及 HTTP authority 均使用原始源。经 Alt-Svc 替代服务发送的请求带有 `Alt-Used`，值为替代服务的 authority。

缓存最多容纳 256 个源，每个源最多 8 项替代服务。同一 runtime 的客户端共享缓存，独立上下文内的客户端也共享缓存。`ma` 默认为 24 小时，并扣除应答的 `Age`。单独的 `clear` 列表项会清除该源的通告，例如在合并字段 `h3=":8443", clear` 中。应用检测到网络变化时，在所属上下文调用 `client.notify_network_change()`，即可清除未设 `persist=1` 的通告，并重置退避和端点屏蔽状态。

启用 DNS 时，连接池在新建直连前查询 HTTPS 记录，跟随一次 AliasMode，并按优先级考虑兼容的 ServiceMode 记录。各记录可为 HTTP/3、HTTP/2 或 HTTP/1.1 提供目标、端口、IPv4 和 IPv6 地址提示及 ALPN。连接池可用地址提示先发起连接，同时继续查询目标的 A 和 AAAA 记录。除非设置了 `no-default-alpn`，服务记录的默认 ALPN 为 HTTP/1.1。AliasMode 目标若有 A 或 AAAA 地址，但没有 HTTPS 记录，连接池会使用这些地址、原始源的端口和默认的协议协商方式。`dns` 提供解析器选项。TLS 和 HTTP 仍使用 URL 中的源身份。

HTTP/3 从 `tls` 继承对端验证策略、客户端凭据、密钥日志和密码学策略。QUIC 始终使用 TLS 1.3，独立于 TCP 的版本设置。继承时会省略 TCP 的记录大小限制、ClientHello 回调和会话票据。可用 `http3_tls` 单独指定 QUIC 策略。通过 `http3_transport` 为直连、自动升级和代理转发的源站连接指定 QUIC 版本等传输选项。复制选项会共享地址验证令牌缓存，重连时也可复用令牌。外层 MASQUE 使用代理链的 `quic_transport`。[客户端证书](../tls/README.zh.md#客户端证书)

如果所有可用 HTTPS 记录都提供 ECH，连接池要求 ECH 协商成功，只使用可应用 DNS ECHConfigList 的原生 TLS 路径。连接池的 TCP 适配器无法应用该配置，因此不会参与这类竞速或回退。
[RFC 9848](https://www.rfc-editor.org/rfc/rfc9848)

已知路径时先启动 QUIC。QUIC 完成 TLS 握手并打开 HTTP/3 控制流和 QPACK 流后才能胜出，打开流的预算为 `http3_race_delay` 和 50 毫秒中的较大值。等待 `http3_race_delay`（默认 250 毫秒）后启动 TCP，QUIC 提前失败时可立即转用 TCP。QUIC 失败会触发该源的退避，初始时间为 `http3_retry_delay`（默认 30 秒），连续失败时可翻倍，最高为初始间隔的 256 倍。退避结束后，已有的 TCP 连接继续处理请求，同时在后台尝试一次 DNS 发现的 HTTP/3 路径。HTTP/3 连接就绪后重置退避，并可处理后续请求。

升级后的 HTTP/3 连接失败时，连接池回退到 TCP，并按[上文](#客户端会重试什么)所列进行重试。Alt-Svc 或 DNS 发现的 HTTP/3 端点返回 421 时，连接池还会停用该连接，并在 `http3_retry_delay` 期间跳过该端点。两种重试均要求 TCP 能满足原始源的 ECH 要求。[RFC 9110 §15.5.20](https://www.rfc-editor.org/rfc/rfc9110#section-15.5.20)

把 `upgrades` 设为 `upgrade_policy::http2` 可关闭 HTTP/3 发现，仍可通过 ALPN 升级到 HTTP/2；设为 `none` 则关闭这两种升级。显式选择 HTTP/3 的请求直接使用 QUIC。HTTP/3 自动发现适用于直连 HTTPS。[RFC 7838](https://www.rfc-editor.org/rfc/rfc7838) · [RFC 9460](https://www.rfc-editor.org/rfc/rfc9460)

## 通过代理复用连接

启用 `proxy = true` 后，可把 `proxy::chain` 赋给 `http::pool_options::proxy`，连接池保留链的副本。设置 `use_environment_proxy = true` 后，每个请求查看 HTTP_PROXY、HTTPS_PROXY、ALL_PROXY 和 NO_PROXY。同名的小写变量优先。显式代理链优先于环境变量，显式空链表示直连。

访问 `http://` 源站时，若使用 HTTP/1 且最后一跳是 HTTP 或 HTTPS 代理，则以绝对形式发送请求目标。代理 URL 含凭据时发送 `Proxy-Authorization`。连接按代理路径复用，可服务多个源站。HTTPS 源站、显式使用 prior knowledge 的 HTTP/2 请求和最后一跳为 SOCKS 的 HTTP/1 请求使用 TCP 隧道，按源站和代理路径复用。HTTPS 在隧道内完成源站 TLS 和 ALPN。HTTP/3 复用 SOCKS UDP 关联，每一跳必须支持 UDP ASSOCIATE。[出站代理链](../proxy/README.zh.md)

## 函数

下面是协议命名空间 `http1::`、`http2::` 和 `http3::` 中的签名。`limits` 和 `client_options` 是各协议自己的类型（`http1::limits`、`http2::client_options` 等）。`pace::http` 中的统一调用名字和参数相同，但没有 `limits` 和 `client_options`，并且每个都另有一个以 `http::protocol` 开头的重载。阻塞形式带 `[[nodiscard]]`。

### 直接调用

```cpp
response get(std::string url, blocking_options wait = {}, limits bounds = {}, client_options options = {});
response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
response fetch(
    std::string url,
    request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
```

每个函数在调用线程上新建一个 `io_context`，在其上运行对应的协程调用，并返回拥有数据的响应。`wait` 是整个调用的总预算，见 [`blocking_options`](../runtime/run.zh.md)。不涉及辅助线程，也没有共享的全局事件循环。不得在 PACE 任务或回调内部进行直接调用。

### 协程调用

```cpp
task<response> async_get(io_context& context, std::string url, limits bounds = {}, client_options options = {});
task<response> async_post(
    io_context& context,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<response> async_fetch(
    io_context& context,
    std::string url,
    request outgoing,
    limits bounds = {},
    client_options options = {}
);

task<response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<response> async_fetch(std::string url, request outgoing, limits bounds = {}, client_options options = {});
```

不带 `io_context&` 的形式在 task 开始运行时取用运行它的 context。返回的 task 是惰性的：在被 `co_await` 或 spawn 之前什么都不做，连 URL 解析也不做。除了 `client_options` 指向的对象，它拥有自己的全部参数。

`async_get` 发送 `GET`。`async_post` 发送 `POST`，正文为 `body`，`Content-Type` 字段为 `content_type`。`async_fetch` 原样发送 `outgoing`（方法、头部、正文、trailer），只有目标和 authority 由 URL 决定。

### `client_options`

每个协议命名空间都有自己的 `client_options`，作为其 URL 调用的最后一个参数。无效的值抛出 `std::invalid_argument`。其中的指针是借用的：所指对象必须比调用活得更久。

| 版本 | 成员 | 含义 |
|:--|:--|:--|
| 三个版本 | `const tls::config* tls = nullptr` | `https://` 源站的 TLS 配置。默认使用系统信任库并验证证书和主机名 |
| `http1::client_options` | `close_policy`、`close_linger` | 响应之后如何关闭连接；见 [HTTP/1 客户端](../http1/client.zh.md) |
| | `allow_http2 = true` | 构建了 HTTP/2 时，允许 `https://` 调用经 ALPN 提供 HTTP/2 并以 HTTP/2 应答 |
| | `const proxy::chain* proxy = nullptr` | 经代理链路由；空指针表示直连 |
| `http2::client_options` | `const proxy::chain* proxy = nullptr` | 经代理链路由；空指针表示直连 |
| `http3::client_options` | `const quic::transport_options* transport = nullptr` | 源站连接的 QUIC 设置；空指针表示使用 `quic::transport_options{}`。它允许 QUIC DATAGRAM 帧时提供 HTTP Datagram |
| | `const proxy::chain* proxy = nullptr` | 经代理链（MASQUE 跳）路由；空指针表示直连 |

`proxy` 在所有构建中都有声明；在没有代理模块的构建中传入非空 `proxy` 会以带 `std::errc::not_supported` 的 `std::system_error` 失败。`tls` 在未启用 TCP TLS 的构建中也有声明。它仅适用于 URL 调用。HTTP/1 的端点调用和已有传输上的连接拒绝非空 `tls`。HTTP/2 和 HTTP/3 已建立连接的接口不接受 `client_options`。

```cpp
// Answer an https URL over HTTP/1.1 only.
auto reply = pace::http1::get("https://example.com/", {}, {}, {.allow_http2 = false});
```

### 使用显式信任配置的调用

各协议的所有 URL 调用都可以通过 `client_options::tls` 指定源站的受信任根证书和[验证模式](../tls/README.zh.md)，包括 `post` 和使用当前上下文的 `async_post`。代理本身的 TLS 设置仍由代理链提供。每次调用都在配置副本上设置 ALPN。请保持原配置存活且不变，直到调用完成，包括任务尚未启动或挂起的时间。`http::client` 连接池单独持有 `pool_options` 中的配置副本。

```cpp
pace::task<pace::http::response> upload(
    std::string url, std::string body, const pace::tls::config& trust
)
{
    co_return co_await pace::http3::async_post(
        std::move(url), std::move(body), "application/json", {}, {.tls = &trust}
    );
}
```

以下重载继续接受单独的 `trust` 参数，效果与 `.tls = &trust` 相同。同时使用两种写法或为 `http://` 指定 TLS 配置都会抛出 `std::invalid_argument`。

```cpp
response get(const tls::config& trust, std::string url, blocking_options wait = {}, limits bounds = {},
             client_options options = {});
response fetch(const tls::config& trust, std::string url, request outgoing, blocking_options wait = {},
               limits bounds = {}, client_options options = {});
task<response> async_get(io_context& context, const tls::config& trust, std::string url, limits bounds = {},
                         client_options options = {});
task<response> async_fetch(
    io_context& context,
    const tls::config& trust,
    std::string url,
    request outgoing,
    limits bounds = {},
    client_options options = {}
);
```

```cpp
pace::tls::config trust;
pace::tls::load_verify_file(trust, "ca.pem");
auto reply = pace::http1::get(trust, "https://localhost:8443/health");
```

### URL 规则

三个协议用同一种方式解析 URL。这是 HTTP 客户端使用的子集，不是通用的 URI 解析器。

- scheme 为 `http` 或 `https`，大小写不限，后接 `://`。
- 主机为数字 IPv4 地址、带方括号的 IPv6 地址（`[::1]`）或 ASCII DNS 名（每个标签 1–63 个字母、数字和 `-`，不以 `-` 开头或结尾；总长不超过 253 个字符）。
- 可选端口为 1 到 65535 的十进制数。`http` 默认 80，`https` 默认 443。
- 路径和查询串按原样发送；空路径变为 `/`，只有查询串没有路径时变为 `/?…`。片段（fragment）被丢弃。
- 会被拒绝的有：userinfo（`user@`）、空格、控制字符、反斜杠、非 ASCII 字符、百分号编码的主机、IPv6 zone 标识以及不带方括号的 IPv6 地址。非 ASCII 的路径和查询字节需自行编码；已有的百分号转义保持不变。

URL 中按原样书写的 authority 成为 `Host` 字段（HTTP/2 和 HTTP/3 上为 `:authority`）。其中的主机部分用于验证服务器证书。默认将 DNS 名称作为 SNI 发送，IP 地址不发送 SNI。`tls::config::server_name` 可以单独覆盖或关闭 SNI。请求中不得包含 `Host` 字段，在 HTTP/2 和 HTTP/3 上也不得包含任何以 `:` 开头的字段。

### 各协议的差异

| | HTTP/1 | HTTP/2 | HTTP/3 |
|:--|:--|:--|:--|
| `http://` | 基于 TCP 的 HTTP/1.1 | 基于 TCP、prior knowledge 方式的 HTTP/2 | 拒绝 |
| `https://` | TLS，ALPN `h2` 和 `http/1.1`（通过代理、未启用 HTTP/2 或 `allow_http2 = false` 时仅 `http/1.1`） | TLS，ALPN `h2` | QUIC，ALPN `h3` |
| 信任类型 | `tls::config` | `tls::config` | `tls::config` |
| 主机名连接尝试 | TCP 上的 Happy Eyeballs | TCP 上的 Happy Eyeballs | QUIC 上的 Happy Eyeballs |
| `client_options` | 关闭策略、`allow_http2`、`proxy`、`tls` | `proxy`、`tls` | `transport`、`proxy`、`tls` |
| 格式错误的响应 | `http::protocol_error` | `http::protocol_error` | `http::protocol_error` |
| 平台 | 全部 | 全部 | POSIX |

HTTP/1 调用发送 `Connection: close`，保留请求的 `version`（空表示 `HTTP/1.1`），响应一完整就结束，不等待服务器关闭连接，见 [`client_options`](../http1/client.zh.md)。没有长度信息的 HTTP/1 响应会一直读到服务器关闭连接。ALPN 选中 HTTP/2 时，HTTP/1 调用沿用缓冲正文、信息性响应和尾字段的限制，也沿用关闭策略及其超时。

## 错误

| 情况 | 异常 |
|:--|:--|
| URL 格式错误、请求中带 `Host`（或伪头部）、带信任参数却用 `http://`、在 HTTP/3 上用 `http://` | `std::invalid_argument` |
| `client_options` 或 `pool_options` 无效 | `std::invalid_argument` |
| 没有 TLS 支持却用 `https://`，没有 DNS 支持却用主机名，没有代理模块却设置 `proxy`，构建中没有的协议 | `std::system_error`，错误码 `std::errc::not_supported` |
| DNS 查询失败或没有返回地址 | 解析器的 `std::system_error`，或 `std::errc::host_unreachable` |
| 连接、TLS 或 QUIC 失败 | `std::system_error`（尝试了多个地址时为最后一个地址的错误） |
| 响应格式错误、被截断或过大 | `http::protocol_error`；响应超出限制时错误码为 `std::errc::message_size` |
| 对端未处理就拒绝了请求 | `http::request_refused` |
| 取消 | `std::system_error`，错误码 `std::errc::operation_canceled` |
| 直接调用：到达截止时间 | 与 `std::errc::timed_out` 比较相等的 `std::system_error` |
| 直接调用：在运行中的 PACE context 内调用 | `std::logic_error`，在任何 I/O 之前抛出 |
| 直接调用：`wait.timeout` 为零或负数 | `std::invalid_argument` |
| 在其他 context 上或 `close()` 之后调用 `http::client` | `std::logic_error` |

4xx 或 5xx 状态是正常响应，不是异常。一次性调用不重试任何东西：连接建立之后发生的失败都会报告出来，即使请求可能已经到达服务器。`http::client` 会重试的情况见[上文](#客户端会重试什么)。

## 线程与并发

协程调用完全在一个 context 上运行，继承 `co_await` 它的 task 的取消令牌和截止时间。它自己没有截止时间；可以用 `with_deadline` 或 `with_options` 加以限制（见[结构化并发](../runtime/structured-concurrency.zh.md)）。任意数量的调用可以在同一个或不同的 context 上并发运行，每个一次性调用都有自己的连接。

`http::client` 属于一个 context：所有调用和 `close()` 都要在那里进行。同一客户端上的调用可以并发运行，并共享它的连接。

直接调用会阻塞调用线程，直到拿到响应或到达截止时间。它不能在 PACE context 内运行，否则会阻塞该 context 的事件循环。其他事件循环（GUI、其他库）检测不到，只会被直接阻塞。它的 `wait.cancellation` 令牌可以从其他线程取消。

## 生命周期与所有权

协程调用拥有自己的 URL、正文、内容类型和请求。`io_context&`、信任配置以及 `client_options` 所指的对象（代理链、QUIC 传输选项、TLS 配置）是借用的，必须比 task 活得更久。返回的 `response` 拥有自己的数据。直接调用借用这些对象到返回或抛出异常为止。

`http::client` 拥有其 `pool_options` 的副本，包括代理链和 TLS 配置。在调用完成前保持客户端存活，并在所属线程上销毁它；销毁与 `close()` 一样会关闭客户端。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `blocking_options::timeout`（直接调用） | 总计 30 秒，涵盖 DNS、连接、TLS、交换和关闭 |
| 协程调用的截止时间 | 无，只受调用方约束 |
| `post` 的 `content_type` | `application/octet-stream` |
| 默认信任 | 系统根证书，验证证书和主机名 |
| 默认 ALPN | `h2` 和 `http/1.1`（HTTP/1 且构建了 HTTP/2）、`h2` 或 `h3` |
| 响应大小 | 各协议的 `limits`（默认 `max_body_bytes` 1 MiB、`max_header_bytes` 16 KiB） |
| `pool_options::upgrades` | `upgrade_policy::any` |
| `pool_options::idle_timeout` | 30 秒 |
| `pool_options::max_idle_connections` | 16 |
| `pool_options::http3_race_delay`、`http3_retry_delay` | 250 毫秒、30 秒 |
| DNS 截止时间与重试 | 解析器的默认值 |
| TCP 连接超时 | 操作系统的默认值 |

## 参见

- [HTTP 消息](README.zh.md)
- [HTTP/1 客户端](../http1/client.zh.md)、[HTTP/2](../http2/README.zh.md)、[HTTP/3](../http3/README.zh.md)
- [`pace::run` 与 `blocking_options`](../runtime/run.zh.md)、[结构化并发](../runtime/structured-concurrency.zh.md)
- [TLS](../tls/README.zh.md)、[DNS](../dns/README.zh.md)、[代理链](../proxy/README.zh.md)
- 教程：[HTTP 客户端](../../tutorial/02-http-client.zh.md)；指南：[HTTP 实用做法](../../guides/http-recipes.zh.md)
