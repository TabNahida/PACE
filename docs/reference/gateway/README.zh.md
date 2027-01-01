<!-- source-hash: 7e4231492d5b -->
# 网关服务

[English](README.md) · [参考](../README.zh.md)

## 概述

`serve_gateway` 在 TCP 监听器上分派 HTTP 和 SOCKS5。`static_files` 提供文件，`reverse_proxy` 带负载均衡地转发到固定上游，`response_cache` 在容量限制内保存响应快照。

| 头文件 | 包 config |
|:--|:--|
| `<pace/gateway.hpp>`（内容在 `<pace/gateway/services.hpp>`：`static_files`、`reverse_proxy`、`response_cache` 及其选项；`<pace/gateway/edge.hpp>`：`serve_gateway`、`gateway_options`、`ech_frontend_options`、`ech_backend_route`；以及[多协议服务器](../http/app.zh.md)） | `http1`（默认开启） |

通过包的 `http1` 配置启用网关；具名模块为 `pace.gateway`，名字位于 `pace::gateway`，它们使用的消息、处理器和路由器位于 `pace::http`。以上游主机名建连需要 `dns = true`。

两个服务都可以隐式转换为 `http::handler`。可以用 [`http1::app::mount` 和 `http1::app::proxy`](../http1/app.zh.md) 挂载，也可以用 [`router::mount`](../http/router.zh.md)；后者通过 `reverse_proxy` 的 `as_handler()` 适配，因此保留流式与隧道路径。隧道建立后双向中继字节。

## 概要

```cpp
#include <pace/gateway.hpp>
#include <pace/http1.hpp>

#include <iostream>

int main()
{
    pace::gateway::static_files_options files;
    files.cache.max_bytes = 64 * 1024 * 1024; // enable the local file cache
    pace::gateway::static_files assets("/assets", "./public", files);

    pace::gateway::reverse_proxy_options proxy;
    proxy.balance = pace::gateway::load_balance::least_connections;
    pace::gateway::reverse_proxy api("/api", {"http://127.0.0.1:9001", "http://127.0.0.1:9002"}, proxy);

    pace::http::router routes;
    routes.mount("/assets", assets).mount("/api", api);
    routes.get("/health", [] { return pace::http::text("ok\n"); });

    pace::run([&](pace::io_context& io) { return pace::http1::serve(io, {"127.0.0.1", 8080}, routes); });
    std::cout << assets.cache_statistics().hits << " cache hits\n";
}
```

## 类型

### `static_files`

```cpp
class static_files
{
public:
    static_files(std::string prefix, std::filesystem::path directory, static_files_options options = {});
    task<http::response> operator()(http::request incoming) const;
    [[nodiscard]] http::response serve(const http::request& incoming) const;
    [[nodiscard]] http::handler as_handler() const;
    bool invalidate(std::string_view path) const;
    void clear_cache() const;
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;
};
```

为 `prefix` 之下的请求路径提供 `directory` 之下的普通文件。构造函数会打开 `directory`，该目录必须存在。副本共享同一个服务及其缓存。

把 `static_files` 直接注册到路由器时，`as_handler()` 让服务器同步调用文件服务。自定义处理函数可以用 `files.serve(req)` 同步取得响应。它只在调用期间借用请求，保留原有路径、请求头和正文。`co_await files(req)` 仍然可用，返回的任务持有请求和服务，直到任务开始执行才读取文件。两种用法共享缓存、路径检查和条件请求逻辑。缓存未命中时，磁盘读取会阻塞调用线程。

- 文件服务应答 `GET` 和 `HEAD`；其他方法得到 405 和 `Allow: GET, HEAD`。不在 `prefix` 之下的路径得到 404。前缀之后的部分做一次百分号解码，然后映射到文件。
- 目录通过其 `index` 文件提供，不重定向，也不生成目录列表。链接到目录时请带末尾的 `/`，以便页面中的相对链接正确解析。
- 响应带有按扩展名得出的 `Content-Type`、`ETag`、`Last-Modified`、`Accept-Ranges: bytes`、`X-Content-Type-Options: nosniff`，以及设置了的 `Cache-Control`。ETag 由内容哈希（XXH64）加文件大小组成，因此任何修改都会改变它，包括大小和时间戳都不变的修改。它不是密码学校验和。
- `If-None-Match`（弱或强标签，或 `*`）产生 304；没有它时，`If-Modified-Since` 与 `Last-Modified` 文本完全相等时也产生 304。
- `GET` 支持一个字节范围：`bytes=a-b`、`bytes=a-` 或 `bytes=-n`，返回 206 和 `Content-Range`；无法满足的范围得到 416。多个范围、其他单位，以及与 ETag 或 `Last-Modified` 不完全相等的 `If-Range` 会被忽略，并发送整个文件。`HEAD` 忽略 `Range`。
- `clear_cache()` 清空本地缓存；`cache_statistics()` 读取它的计数器。

**路径安全。** 以下情况以 400 拒绝：无效的百分号转义、`.` 和 `..` 路径段、控制字节、反斜杠、Windows 备用数据流（`:`）、以点或空格结尾的路径段、不是 UTF-8 的路径段，以及隐藏路径段（以 `.` 开头），除非设置了 `allow_dotfiles`。文件名在所有平台上都按 UTF-8 处理。从不跟随符号链接，无论它是文件本身还是中间目录；Windows 上还拒绝 reparse point，并检查打开的文件的最终路径是否位于根目录之下。Windows 还会对最终路径中的各级名称再次应用隐藏路径段规则，因此 8.3 短文件名（例如指向 `.git` 的 `GIT~1`）得到 404，除非设置了 `allow_dotfiles`。配置的 `index` 不受隐藏路径段规则限制。不存在的文件以及普通文件以外的任何东西得到 404。根目录本身是可信的：只发布其全部内容都可以对外提供的目录。

**读取。** 文件在事件循环上同步读取，以缓冲正文返回，大小上限为 `max_file_bytes`。更大的文件得到 500，正文为 `File exceeds the configured size limit`：请求本身有效，限制来自服务器，因此没有合适的 4xx 状态码。没有 `sendfile`、异步磁盘 I/O 或流式发送。默认情况下，命中缓存也会复制正文。启用 `share_cached_body` 后可共享不可变正文。请让提供的文件保持较小；大量或冷门的大文件应交给专门的文件服务器。
禁用缓存时，每次请求都会打开文件、读取当前元数据，并对实际提供的字节计算哈希。同一线程连续遇到相同的时间戳时，会复用已格式化的 `Last-Modified` 日期。

**本地缓存。** 当 `options.cache.max_bytes` 非零时，缓存以解码后的 URL 路径为键，保存 200 响应，忽略查询串。
请求带非空 `Cache-Control` 或 `Pragma` 时，跳过本地缓存的读取和写入。`options.cache_control` 单独控制发给客户端的响应头。

默认的 `revalidate = false` 使用 TTL，条目在过期、淘汰或主动失效前可以复用。
在元数据可靠的本地 POSIX 文件系统上，启用 `revalidate = true` 后会核对设备号、inode、长度、修改时间和状态变更时间。
`revalidate_interval` 默认为零，每次请求都会检查。只有读取前后版本一致的文件才会进入缓存。
刚修改的文件会直接读取。变更时间戳所在的那一秒结束后，还要再过一整秒，文件才能进入缓存。Windows 上启用重新验证会绕过缓存。

把间隔设为正数后，修改、替换或删除文件可能要到下一次检查才可见。
每个文件的间隔从最近一次成功检查元数据时开始，使用单调时钟计算。命中不会推迟下次检查。
如果检查后发现文件未变，仍可复用原来的不可变正文。原始 TTL 独立生效，重新验证也不会延长它。
负间隔会抛出 `std::invalid_argument`。如果文件系统可能返回过期元数据，且需要改动立即可见，请关闭缓存。

```cpp
pace::gateway::static_files_options options;
options.cache.max_bytes = 32 * 1024 * 1024;
options.revalidate = true;
options.revalidate_interval = std::chrono::milliseconds{100};
pace::gateway::static_files files("/assets", "./public", options);

// 替换 ./public/app.js 后，让共享此服务的所有工作线程立即丢弃旧条目。
files.invalidate("/assets/app.js");
```

`invalidate(path)` 接受带挂载前缀的 URL 路径，与请求使用相同的百分号解码、路径段检查和斜杠归一化规则。
查询串被忽略。包含片段、超出挂载前缀或无效的路径会抛出 `std::invalid_argument`。
目录和配置的索引文件一起失效。其他 URL 键需要分别处理，包括单独提供的预压缩文件。
返回值表示是否移除了条目。即使当前没有条目，失效前开始的文件读取也不能在失效后重新写回旧版本。
整棵目录更新后可调用 `clear_cache()`。两个接口对服务副本及各工作线程的缓存都生效，正在发送的响应仍可读完原正文。

未启用缓存时，响应一直持有计算 ETag 所用的文件字节，直到发送完成。并发修改会影响后续请求。即使当前客户端读取较慢，它收到的仍是本次计算 ETag 时的内容。

### `static_files_options`

```cpp
struct static_files_options
{
    std::string index = "index.html";
    std::size_t max_file_bytes = std::size_t{8} * 1024 * 1024;
    bool allow_dotfiles = false;
    std::string cache_control = "no-cache";
    cache_options cache{};
    bool revalidate = false;
    bool share_cached_body = false;
    std::chrono::milliseconds revalidate_interval{0};
};
```

| 成员 | 含义 |
|:--|:--|
| `index` | 目录对应的文件：一个文件名，不含分隔符、`%`、`.` 或 `..`。为空表示目录得到 404 |
| `max_file_bytes` | 提供的最大文件；更大的文件得到 500 |
| `allow_dotfiles` | 提供以 `.` 开头的路径段 |
| `cache_control` | 发给客户端的 `Cache-Control` 值；为空则不发送。与本地缓存无关 |
| `cache` | 本地缓存；`cache.max_bytes` 为 0 时禁用 |
| `revalidate` | 使用文件元数据重新验证缓存，默认为 false |
| `share_cached_body` | 命中缓存时复用不可变正文，默认为 false |
| `revalidate_interval` | 启用重新验证后，两次元数据检查的间隔。默认 0 ms，逐请求检查 |

启用 `share_cached_body` 后，用 `response::body_view()` 统一读取新加载和已缓存的内容。部分范围只复制选中的字节。
清空缓存或替换文件不影响正在传输的响应。缓存预算只统计仍在缓存里的条目，发送中的旧文件可能暂时占用额外内存。

### `reverse_proxy`

```cpp
class reverse_proxy
{
public:
    reverse_proxy(std::string prefix, std::vector<std::string> upstreams, reverse_proxy_options options = {});
    task<http::response> operator()(http::request incoming) const;
    [[nodiscard]] http::handler as_handler() const;
    void clear_cache() const;
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;
};
```

将 `prefix` 下的请求转发到 `upstreams` 中的一个上游。副本共享服务和缓存。基础 URL 的主机、端口和
路径遵循[客户端 URL](../http/clients.zh.md#url-规则)的语法。

| 方案 | 上游协议 | 包配置 |
|:--|:--|:--|
| `http://` | TCP 上的 HTTP/1.1 | `http1` |
| `https://` | TLS 上的 HTTP/1.1 | `tls = true` |
| `h2://` | TLS 上的 HTTP/2，ALPN 为 `h2` | `http2 = true, tls = true` |
| `h2c://` | 使用先验知识的明文 HTTP/2 | `http2 = true` |
| `h3://` | QUIC 上的 HTTP/3 | `http3 = true` |

明文方案的默认端口为 80，加密方案为 443。连接 `h2://` 上游时，网关仅通告 `h2`，支持两种版本的上游会协商
HTTP/2。加密上游依据系统根证书验证。需要私有根证书、客户端证书、证书固定或其他验证策略时，把 `upstream_tls` 设为一个 `tls::config`；代理复制它，并按方案设置 ALPN。

**转发。** 启用 `strip_prefix` 时，代理删除挂载前缀，再加上上游的基础路径。保留方法和查询串，并把 `Host`
或 `:authority` 默认改为上游地址。可用 `preserve_host` 保留客户端的值，或用 `upstream_authority` 指定固定值。
代理移除逐跳字段、`Connection` 点名的字段，
以及 `Forwarded` 和 `X-Forwarded-*`，并添加 `forwarded` 所选的客户端身份字段（见下文）。客户端请求
`TE: trailers` 时，代理向 HTTP/2 和 HTTP/3 上游转发这一字段。
响应中的 `Connection` 若点名 `Content-Type`，代理会在转发或缓存前移除该内容类型。挂载的
HTTP/2 或 HTTP/3 上游支持请求与响应正文的并发流式传输。当前数据写入下游后才继续读取上游。
请求和响应末尾的 trailer 字段会转发，HTTP/1.1 响应可用分块编码发送。响应正文的总大小受
`max_response_bytes` 限制。从 1.2.1 起，挂载的代理向 HTTP/1.1 上游分块转发上传，并流式转发相应的响应和
通过 `Accept: text/event-stream` 请求的事件流。代理不会重放流式上传。普通无正文 HTTP/1 请求的响应默认采用缓冲模式。
直接调用 `operator()` 和未配置应用路由时的可缓存 GET 也采用缓冲模式。挂载的代理同时配置 `route` 和缓存预算时，
未命中的响应会流式转发。
此响应上限与下游请求的正文限制独立。HEAD 和 304 响应保留上游给出的表示长度，204 响应不带正文分帧字段。
代理按顺序转发最多八个信息性响应头，再转发最终响应。101 仍按 Upgrade 处理。

**路径范围。** 代理按收到的原样转发路径，不做规范化。为了防止会做规范化的上游被引到挂载前缀和上游基础路径之外，
路径出现以下情况时，代理不联系上游，直接回应 400（`Invalid path`）：含有 `.` 或 `..` 路径段，无论是直接写出还是写成
`%2e`（不区分大小写），点号后面跟着 `;参数` 时也一样；含有编码的斜杠或反斜杠（`%2f`、`%5c`）；含有未编码的反斜杠；含有编码的 NUL（`%00`）；含有 `%u` 转义；或含有解码后不是 UTF-8 的转义（例如超长编码的点号 `%c0%ae`）。
路径段内其他位置的点号（`/.well-known/`、`a..b`）和查询串中的任何内容都可以通过。无法按上游协议写出的请求（例如发往
HTTP/1.1 上游、目标中带空格的 HTTP/2 请求）得到 400（`Invalid request`）。
[RFC 9110 §15.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.2)

对于仅用一组响应头表示错误的 gRPC 调用，HTTP/2 代理会在 HEADERS 上保留 `END_STREAM`。
调用方可以读取原始状态、错误消息和附带的元数据。有正文时，最终尾字段仍然单独发送。

对于已缓冲且没有尾字段的响应，HTTP/1 会把最终响应头和不超过 16 KiB 的正文一起写入。
正文更大时，先写响应头，再从原有缓冲区发送正文。响应提交后若写入失败，即使处理器捕获了错误，
服务器也会关闭连接。

对于流式交换，`timeout` 只约束收到最终响应头之前的阶段。收到响应头后，`stream_idle_timeout` 限制双向空闲时间，
`stream_timeout` 限制余下交换的总时长。如果上游在给出完整响应后停止接收上传，网关会发完响应，然后关闭仍有
未读请求字节的 HTTP/1 连接。

**HTTP/1.1 上游连接。** 设置 `options.http1_connection = gateway::http1_connection_policy::omit` 可以禁止升级，
并沿用 HTTP/1.1 默认的持久连接。路由回调可通过 `upstream_route::http1_connection` 覆盖代理设置。
同一次交换中的重试、流式上传和直接转发都采用这次决策，下游连接仍按原有规则复用。

| 策略 | 普通 HTTP/1.1 上游请求 | Upgrade 或扩展 CONNECT |
|:--|:--|:--|
| `automatic`（默认） | 发送 `Connection: keep-alive`，允许复用 | 协商 |
| `omit` | 省略 `Connection`，允许复用 | 禁止 |
| `close` | 新建连接并发送 `Connection: close`，不进连接池 | 禁止 |
| `upgrade_or_close` | 与 `close` 相同 | 协商 |

禁止升级时，代理按普通请求转发带有升级意向的 HTTP/1.1 请求。调用请求头编辑回调前，PACE 会移除
`Upgrade`、`Connection` 及其指定的字段。若上游擅自返回 101，代理会丢弃连接并返回 502。
禁止扩展 CONNECT 时，代理在连接上游前返回 501。路由回调在读取正文前检查原始请求头。
禁止升级的请求仍可流式上传正文。通过路由回调建立 HTTP/1.1 隧道仍要求 Upgrade 请求不带正文。
普通 HTTP/2 和 HTTP/3 流继续按原有规则复用连接，不携带这些逐跳字段。
构造时传入无效策略会抛出 `std::invalid_argument`，路由返回无效策略会得到 502。

**隧道。** 用 `router::mount`（或调用 `as_handler()` 的 `http::make_handler`）挂载代理，或将 `reverse_proxy::as_handler()` 交给服务器；单独的 `operator()` 只处理缓冲请求。若多路复用上游通告了
扩展 CONNECT 支持，网关会直接转发 HTTP/2 或 HTTP/3 的扩展 CONNECT，并保留应答状态和协商的 WebSocket
子协议与扩展。扩展 CONNECT 被拒绝时，代理转发响应正文和尾字段。若上游没有通告，或下游使用 HTTP/1 Upgrade，网关会向同一上游地址和端口建立独立的 HTTP/1.1
连接。需要回退时，请在该地址提供 HTTP/1.1。对于 WebSocket，代理生成并校验 HTTP/1 的握手挑战，再把
成功的 101 转成 200 发给扩展 CONNECT 客户端。自定义协议 token 随 Upgrade 转发。

握手占用一个请求名额，并受请求截止时间约束。隧道建立后改用隧道的空闲和总时长限制。通往 HTTP/1 上游的隧道
独占一条上游连接，因此在关闭前一直计入 `max_connections`；多路复用的 HTTP/2 或 HTTP/3 会话上的隧道只是其中一条流，
会释放请求名额。`max_tunnels`（默认 32）同时限制握手和已建立的隧道，已建立的隧道连续 `tunnel_idle_timeout`（默认 5 分钟）没有流量就会关闭。应用路由可调用 `body_writer::accept_tunnel()` 接受普通 CONNECT。

**固定上游虚拟主机。** 设置 `options.upstream_authority = "backend.example:8080"` 即可指定虚拟主机，无需包装代理处理函数。
构造代理时会校验主机名和可选端口，拒绝同时启用 `preserve_host = true`。代理按原样发送配置值。
连接地址和 TLS 验证名称仍由上游 URL 决定。路由回调、缓存键和转发字段使用下游请求中的主机信息。

**客户端身份。** 默认（`forwarded_headers::none`）上游得不到任何客户端信息：入站的 `Forwarded` 和 `X-Forwarded-*`
字段被移除，也不添加新的，与 1.0 相同。`preserve_host` 向所有上游协议发送客户端的 `Host` 或 `:authority`，而不是
上游地址（没有 `Host` 的 HTTP/1.0 请求使用上游地址）。`forwarded` 添加的字段描述下游这一跳：

| 字段 | 值 |
|:--|:--|
| `Forwarded`（[RFC 7239](https://www.rfc-editor.org/rfc/rfc7239)） | `for=<客户端>;proto=<http 或 https>;host=<Host>`；IPv6 客户端写作 `for="[2001:db8::1]"`，带端口的 host 加引号，没有连接信息的请求（直接调用 `operator()`）为 `for=unknown` |
| `X-Forwarded-For` | 客户端地址 |
| `X-Forwarded-Proto` | TLS 和 HTTP/3 下游为 `https`，否则为 `http` |
| `X-Forwarded-Host` | 客户端发送的 `Host` 或 `:authority`（若有） |

客户端地址是请求的下游对端：在配置了 [`proxy_protocol`](../net/tcp.zh.md) 的监听器上是可信 PROXY 头部报告的地址，
否则是套接字的对端（HTTP/3 为 QUIC 路径的对端）；IPv4 映射的 IPv6 地址按 IPv4 书写。LOCAL 命令或 UNKNOWN 地址族的
PROXY 头部不报告客户端，此时对端就是负载均衡器本身：如果 `trusted_proxies` 列出了该负载均衡器，客户端在这类连接上
发来的字段会被保留。

**信任。** 客户端发来的转发字段是任何人都能伪造的声明，因此代理从不原样传递。`forwarded` 不添加的那类字段总是被
移除。它添加的那类字段会被移除并重新生成，除非客户端地址位于 `trusted_proxies` 中；`trusted_proxies` 是位于本代理
之前的代理的数字 CIDR 网段（`"10.0.0.0/8"`、`"::1"`）。对可信对端，代理追加自己这一跳：
`Forwarded: <对方的值>, for=<对端>;…` 和 `X-Forwarded-For: <对方的值>, <对端>`，并保留对方的 `X-Forwarded-Proto` 和
`X-Forwarded-Host`（它们描述原始客户端）；对方的其他 `X-Forwarded-*` 字段仍被移除。字段名匹配时忽略大小写，并把
`_` 视同 `-`，因为 CGI、WSGI、PHP 和 Rack 会把 `X_Forwarded_For` 读成 `X-Forwarded-For`。其他客户端地址字段，例如
`X-Real-IP`、`True-Client-IP` 或 `CF-Connecting-IP`，不会被移除；上游不得信任它们。只列出你自己运行的代理的地址：
这些列表中第一个不可信地址左边的内容，可信程度不会超过该地址。这些字段对所有上游协议添加，在 Upgrade 和扩展
CONNECT 路径上也添加。

**HTTP/2 和 HTTP/3 上游的 authority。** 启用 `preserve_host` 时，代理把每个 authority 的客户端 host 写成同一种形式：
小写、去掉末尾的点和下游方案的默认端口、IPv6 地址采用规范形式。一个 HTTP/2 或 HTTP/3 会话只携带一个 `:authority`，
因此代理按 authority 保留上游会话：每个上游、每个 worker 最多 `max(1, max_idle_connections)` 个 authority 持有会话，
且不超过 `max_connections`。请求其他 authority 时，代理会关闭另一 authority 最久未使用的空闲会话以腾出位置，否则像
连接池已满时那样等待。每个新 authority 都要付出一条连接及其握手的代价，不断变换主机名的客户端可以让代理为每个名字
重新连接。请在只接受固定主机名的站点上对 HTTP/2 和 HTTP/3 上游使用 `preserve_host`，或者使用 HTTP/1.1 上游，其连接池中的
连接可以携带任意 `Host`。

**PROXY 协议。** 用 `upstream_proxy_protocol` 在上游 TCP 连接的 TLS 或 HTTP 字节之前发送 V1 或 V2 头部。
头部携带客户端地址以及来自可信连接的 V2 TLV；每次交换使用独立的 TCP 连接。使用 HTTP/3 上游时请保留此选项
的默认值。[边缘网关教程](../../tutorial/16-edge-gateway.zh.md)

**负载均衡。** 每个 worker 为每个上游维护自己的连接池和计数器。

- `round_robin` 在可用上游之间轮转。`least_connections` 统计活动请求和已建立的隧道，同等负载时轮转。
- 代理在对端流上限内复用会话。连接池饱和时尝试其他可用上游。HTTP/3 会话的流额度耗尽且不能再建连时，可在获取连接的截止时间内等待 MAX_STREAMS。
- 连接进入排空状态后，如果请求尚未被对端处理、网关尚未读取上传字节且未发送响应，可在新会话上重试一次。
- 冷却期之外没有上游能接收请求时（各自达到 `max_connections`，升级请求则为 `max_tunnels`，或没有可等待的流额度），代理返回 503。收到响应头之前单条流被复位时，只有该请求收到 502。最终响应头发送之后的故障会中断下游响应。
- **被动摘除。** 连接失败、TLS 失败、传输错误或格式错误的响应会让该上游在发现问题的 worker 上进入时长为 `fail_timeout` 的冷却。未能在 `timeout` 之前建立的连接按连接失败处理。对 HTTP/1.1 上游，请求在已建立的连接上到达 `timeout` 时，只有连续第三次超时且其间没有完成任何响应才开始冷却；对 HTTP/2 和 HTTP/3，请求超时从不触发冷却。超过 `max_response_bytes` 的响应得到 502，且从不触发冷却，因为上游已经作答。冷却期间代理把请求发给其他上游，并且绝不会为了冷却中的上游而绕过只是繁忙的健康上游。所有上游都在冷却时，代理仍会尝试它们而不是回应 503，因此只有一个上游的代理会一直尝试它。
- 每个上游最多保留 `max_idle_connections` 条空闲连接，超过 `idle_timeout` 的空闲连接在复用前丢弃；空闲期间已被上游关闭或写入过数据的明文 HTTP/1.1 连接也同样丢弃。
- **失效连接。** 上游可能恰好在代理复用某条空闲 HTTP/1.1 连接时关闭它。连接池中的连接在收到任何响应字节之前失败时，代理会在新连接上把 `GET`、`HEAD`、`PUT`、`DELETE`、`OPTIONS` 或 `TRACE` 请求重发一次。其他方法得到 502（`Upstream closed the connection`），因为上游可能已经处理了该请求。两种情况都不触发冷却。

**代理缓存。** `options.cache.max_bytes` 非零时，代理只在以下条件全部满足时缓存响应：

- 请求是没有正文的 `GET`，目标不超过 4096 字节，且不带 `Authorization`、`Cookie`、`Range`、任何 `If-*` 字段、`Cache-Control` 或 `Pragma`；
- 响应是 200，其 `Cache-Control` 含 `public` 或 `s-maxage`，不含 `private`、`no-cache`、`no-store` 或无法识别的指令，并且没有 `Set-Cookie`、`Vary`、`Content-Range` 或 `Pragma`。

默认键由下游的 `Host` 加上带查询串的完整目标组成。生存时间取配置的 TTL 与上游新鲜度中较小者，并按其 `Date` 和 `Age` 扣减。缓存命中时带有更新后的 `Age`。这里只实现了 RFC 9111 的一部分。

在 POSIX 上，未启用缓存和应用路由且上游均为 HTTP/1 时，代理可在下游明文 HTTP/1.1 无正文请求的头部通过校验后直接转发，沿用两端解析出的 Connection 指定字段，并在最终响应头之前转发临时响应。分块请求、升级请求以及配置了下游流式正文上限或写超时的路由仍走流式处理器。

**大响应边读边发。** 设置 `options.relay_threshold = 131072`，让上述直连路径在上游也是明文 HTTP/1.1 时，
对无正文 GET 的最终 200 响应按大小选择转发方式。仅在已验证的 `Content-Length` 达到阈值且未超过
`max_response_bytes` 时生效。默认值 0 保持缓冲。HEAD、分块响应、缓存和自定义路由仍沿用原来的处理方式。

代理先发送经过过滤的响应头和已收到的正文，保留原始长度。随后每次最多读取
`relay_window` 字节，等写完再继续读取。默认 64 KiB，可设为 1 到 262144 字节，超出范围会在构造时抛出
`std::invalid_argument`。窗口不改变启用阈值或正文上限。临时缓冲区最多与待转发的剩余正文一样大。
大文件可试用 128 或 256 KiB 来减少读写次数。与默认值相比，后者每条正在转发的响应最多多占用 192 KiB。
建议同时比较小请求尾延迟和内存占用。
收到响应头后使用 `stream_idle_timeout` 和 `stream_timeout`。客户端写入失败不会让上游进入冷却。
超限仍返回 502。响应发出后若上游截断或超时，代理会关闭连接，观测记录保留 200 并标记 `aborted`。
需要在截断时替换整条响应的服务应保留默认配置。

**修改响应头。** 将回调放在代理选项中，直接注册原生 handler。额外的转发 lambda 会让分发器走通用流式路径。

```cpp
pace::gateway::reverse_proxy_options options;
options.relay_threshold = 131072;
options.http1_response_headers = [](unsigned status, pace::http::header_map& fields) {
    if (status == 200) {
        fields.push_back({"X-Edge", "ok"});
    }
};
app.proxy("/", "http://127.0.0.1:9001", options);
```

在上述直连路径上，代理检查上游最终响应头、移除逐跳字段后，在提交响应之前调用回调。
缓冲和边读边发都支持。临时响应、代理自己生成的错误和通用流式路径不调用回调。
多个 worker 可同时调用，回调应避免阻塞，也不要保留字段引用。
回调抛异常、写入无效字段、逐跳字段、报文定界字段或 `Connection` 指定的字段会得到本地 500。
正文随后仍可能中断，请用完成回调记录访问日志。升级后请重新编译使用代理选项或观察器的程序。

**跨协议修改字段。** `request_headers` 和 `response_headers` 可分别启用，覆盖 HTTP/1、HTTP/2 和 HTTP/3，包括 TLS、流式上传和有界转发。

```cpp
pace::gateway::reverse_proxy_options options;
options.request_headers = [](const pace::http::request& original, pace::http::header_map& fields) {
    fields.remove("X-Client-ID");
    fields.set("X-Original-Target", original.target);
};
options.response_headers = [](unsigned status, pace::http::header_map& fields) {
    if (status == 200) {
        fields.set("X-Edge", "ok");
    }
};
```

代理过滤逐跳字段并处理转发策略后，在每次向上游发送前执行 `request_headers`。重试会从干净的字段重新开始。回调中的只读请求保留原始目标和字段，流式请求此时只提供请求头。Host、报文定界、Early-Data 和升级协商由协议管理。缓存命中和本地拒绝不会向上游发送请求。缓存键取自修改前的请求。如果修改会改变响应内容，请用 `cache_scope` 隔离，或关闭缓存。

`response_headers` 在发送最终响应头之前执行，覆盖缓存命中、代理生成的 502、503、504 等错误和成功的升级，跳过临时响应。配置了 `route` 时，先执行代理回调，再执行 `upstream_route::response_headers`。缓存保存过滤后的上游响应，追加的 `Set-Cookie` 等字段仅影响当前回复。回调抛异常，或添加无效字段、逐跳字段、`Connection` 指定的字段或定界字段时，代理返回本地 500，不会再次调用回调。多个 worker 可并发执行这些同步回调，请勿保留引用或阻塞 worker。

同时配置 `response_headers` 和仅作用于直连的 `http1_response_headers` 时，构造函数抛出 `std::invalid_argument`。两个新回调均为空时，代理沿用现有分发路径。

### 应用路由与连接复用

1.2.3 新增 `reverse_proxy_options::route`。设置后，代理会在选择连接池之前对每个原始请求头调用该异步函数。
返回的 `upstream_route` 存活到本次交换或隧道结束。请复制后续回调要用的字段，转发过程会改写请求。
升级时请重新编译使用方，选项结构体布局已变化。

逻辑上游的协议、authority 和基路径固定时，应用可以在 `route` 内逐请求选择实际节点，按值捕获目的地址交给
`connect` 或 `connect_quic`。连接池命中会跳过拨号，因此应把节点标识和传输身份写入 `reuse_scope`，或省略它以禁用复用。
切换节点时另行决定对象能否共享，内容或权限变化时更新 `cache_scope`。节点发现和跨节点调度由应用负责。

- 设置 `rejection` 可直接返回本地响应，例如 403。代理不会查池、拨号或改写该响应。
- 省略 `reuse_scope` 表示每次都新建连接。显式空串是可复用的键。每个 worker 按上游和键隔离连接，
  HTTP/2 和 HTTP/3 还要求同一 `:authority`。把下游会话、已验证的主机、路由版本及信任策略等边界编码进键。
  各组共用上游容量和冷却时间。复用的传输需要自行持有计量状态。
- 对允许的请求始终提供相应工厂。需要新连接时，`connect` 接收 `upstream_target`，返回当前上下文上已连接的
  `any_stream`。其中 `host` 和 `port` 来自配置，`authority` 是转发的 HTTP 主机信息。`protocol` 是本次所需的
  `upstream_protocol`（`http1`、`http2` 或 `http3`）。升级回退到 HTTP/1 时也会调用 `connect`。
  应用负责解析地址，并在 `secure` 为真时完成 TLS 和对端验证。加密 HTTP/2 需要 ALPN `h2`，明文 h2c 无 ALPN，
  HTTP/1 允许空值或 `http/1.1`。HTTP/2 和升级需要全双工流。启用 HTTP/3 时，
  `connect_quic` 返回同一上下文上已连接、协商了 `h3` 的 `quic::connection_base`。
- 缺失工厂、连接失败或协议不匹配通常返回 502。代理超时返回 504，外层取消继续向上传递。
  代理不会自行直连。安全重试沿用本次授权和工厂。分帧、尾字段、流复用和升级后的双向转发由代理处理。
- `max_request_bytes` 和 `max_response_bytes` 可收紧正文上限。已知请求过大时在拨号前返回 413，
  流式上传按块检查，之前的块可能已发出。响应过大且尚未提交时返回 502，提交后中断流。
  显式设置响应上限时，挂载的代理对普通 HTTP/1 GET 也采用流式处理。`operator()` 仍在缓冲后检查路由上限。
  `response_headers(unsigned status, http::header_map& fields)` 在代理过滤后、发出最终响应头前执行，可替换 `Alt-Svc`。
- 配置 `route` 时，构造函数拒绝启用 `upstream_proxy_protocol` 或 `upstream_tls`。参见[教程示例](../../tutorial/14-gateway.zh.md)。

**应用路由缓存（1.3.4）。** 将 `options.cache.max_bytes` 设为正数，并在授权通过后返回非空的
`upstream_route::cache_scope`。省略该字段或返回空字符串时，代理跳过缓存读写。每次查找前都会执行 `route`，
包括长连接上的后续请求和多路复用的每个流。拒绝、取消和当次请求的限额仍然生效。缓存正文超过当次响应上限时返回
502。代理对每次回复执行 `response_headers`，不会把这些修改存入缓存。

应用自行定义作用域字符串。它与 `reuse_scope` 独立，两个会话可以使用各自的连接并共享同一份内容。
建议将租户、逻辑源站和策略版本编码进作用域，切源或撤权时更换。只有内容可互换的副本才应共享作用域。
慢请求完成时只会回填原来的键。键还包括协议方案、下游主机和端口、含查询串的目标以及 `Accept` 和 `Accept-*` 字段。

只有确认无正文的 GET 才能参与缓存。升级、gRPC、携带尾字段的请求和事件流请求均绕过缓存。
流式转发未命中的响应时，代理最多复制 `max_object_bytes` 字节正文。并发回填共用一份独立的 `max_bytes` 预留预算。
预算不足或正文超过额度时，转发继续。代理只存入完整、符合缓存条件且不带尾字段的响应。
`reverse_proxy_options`、`upstream_route` 和 `request_outcome` 的布局有变化，升级时请重新编译使用方。

### `reverse_proxy_options`, `load_balance`, `forwarded_headers`, `http1_connection_policy`

```cpp
enum class load_balance
{
    round_robin,
    least_connections
};

enum class http1_connection_policy
{
    automatic,
    omit,
    close,
    upgrade_or_close
};

struct reverse_proxy_options
{
    load_balance balance = load_balance::round_robin;
    bool strip_prefix = true;

    std::size_t max_connections = 64;
    std::size_t max_idle_connections = 16;
    std::size_t max_tunnels = 32;
    std::size_t max_response_bytes = std::size_t{8} * 1024 * 1024;

    std::chrono::milliseconds timeout{30000};
    std::chrono::milliseconds idle_timeout{30000};
    std::chrono::milliseconds fail_timeout{1000};
    std::optional<std::chrono::milliseconds> stream_idle_timeout{std::chrono::seconds(60)};
    std::optional<std::chrono::milliseconds> stream_timeout{};
    std::optional<std::chrono::milliseconds> tunnel_idle_timeout{std::chrono::minutes(5)};
    std::optional<std::chrono::milliseconds> tunnel_timeout{};

    std::optional<tls::config> upstream_tls{}; // with PACE_HAS_TLS
    std::optional<proxy_protocol::version> upstream_proxy_protocol{};

    cache_options cache{};

    bool preserve_host = false;
    forwarded_headers forwarded = forwarded_headers::none;
    std::vector<std::string> trusted_proxies{};
    std::function<task<upstream_route>(const http::request&)> route{};
    std::optional<std::string> upstream_authority{};
    std::size_t relay_threshold = 0;
    std::function<void(unsigned, http::header_map&)> http1_response_headers{};
    std::function<void(const http::request&, http::header_map&)> request_headers{};
    std::function<void(unsigned, http::header_map&)> response_headers{};
    std::size_t relay_window = std::size_t{64} * 1024;
    http1_connection_policy http1_connection = http1_connection_policy::automatic;
};

enum class forwarded_headers
{
    none,
    forwarded,
    x_forwarded,
    both
};
```

字段按上游选择、每个上游的上限、超时、上游传输、缓存和客户端身份分组；指定初始化器按这一顺序书写。每项上限都按上游、按 worker context 计。可选时长为空时关闭对应限制；设置的值必须为正。

| 成员 | 含义 |
|:--|:--|
| `balance` | 上游选择方式，按 worker context 计 |
| `strip_prefix` | 转发前去掉挂载前缀 |
| `max_connections` | 并发请求数和正在进行的升级握手，加上通往 HTTP/1 上游的已建立隧道。至少为 1 |
| `max_idle_connections` | 保留的空闲 keep-alive 连接数；不超过 `max_connections` |
| `max_tunnels` | 通往任意上游协议的升级握手与已建立隧道。设为 0 拒绝所有升级 |
| `http1_response_headers` | 直连路径上修改已过滤的上游最终响应头 |
| `request_headers` | 每次向上游发送前修改已过滤的请求字段 |
| `response_headers` | 所有协议上修改最终响应字段，包括本地回复和缓存命中 |
| `relay_threshold` | 固定长度响应边读边发的最小字节数，0 表示关闭 |
| `relay_window` | 每次读上游正文的最大字节数，取值 1 到 262144，默认 65536 |
| `http1_connection` | HTTP/1.1 上游连接复用和隧道协商策略 |
| `max_response_bytes` | 上游正文的最大字节数 |
| `timeout` | 必须为正，涵盖到收到缓冲响应、流式响应头或完成升级握手为止的阶段。到期得到 504 |
| `idle_timeout` | 空闲连接超过此时长后丢弃而不复用；不能为负 |
| `fail_timeout` | 上游在连接、传输或协议故障之后，或 HTTP/1.1 连续三次超时之后的冷却时长（见被动摘除）；不能为负 |
| `stream_idle_timeout` | 流式响应头之后允许连续空闲的最长时间。为空时不限 |
| `stream_timeout` | 流式响应头之后允许持续的最长时间。为空（默认）时不限 |
| `tunnel_idle_timeout` | 已建立的隧道允许连续空闲的最长时间。为空时不限 |
| `tunnel_timeout` | 已建立的隧道允许持续的最长时间。为空（默认）时不限 |
| `upstream_tls` | 用于 `https`、`h2` 和 `h3` 上游的客户端 TLS 配置，由服务复制保存；ALPN 按方案替换。为空时依据系统根证书验证 |
| `upstream_proxy_protocol` | 发往上游的 PROXY 头部版本，可不设置 |
| `cache` | 共享的代理缓存。`cache.max_bytes` 为 0 时禁用 |
| `preserve_host` | 向上游发送客户端的 `Host` 或 `:authority`，而不是上游地址 |
| `upstream_authority` | 固定上游 `Host` 或 `:authority`，可带端口 |
| `forwarded` | 要添加的客户端身份字段：`none`、`forwarded`（RFC 7239 `Forwarded`）、`x_forwarded`（`X-Forwarded-For`、`-Proto`、`-Host`）或 `both`；见[客户端身份](#reverse_proxy) |
| `trusted_proxies` | 下游对端的数字 CIDR 网段，来自这些对端的转发字段会被保留并追加；`forwarded_headers::none` 时忽略 |

### `response_cache`

```cpp
class response_cache
{
public:
    explicit response_cache(cache_options options = {});
    ~response_cache();
    response_cache(const response_cache&) = delete;
    response_cache& operator=(const response_cache&) = delete;
    [[nodiscard]] std::optional<cache_hit> get(std::string_view key) const;
    [[nodiscard]] std::optional<cache_copy> get_copy(std::string_view key) const;
    void put(std::string key, http::response value, std::chrono::seconds ttl);
    void clear();
    [[nodiscard]] cache_statistics statistics() const;
};
```

线程安全的不可变响应缓存，按字符串键存取，分为若干独立加锁的分片，以 CLOCK 算法淘汰。它存储交给它的任何内容；上面的 HTTP 规则属于使用它的服务。

```cpp
struct cache_hit
{
    std::shared_ptr<const http::response> response;
    std::chrono::seconds age{};
};

struct cache_copy
{
    http::response response;
    std::chrono::seconds age{};
};
```

命中结果携带存储的响应（共享快照，或拥有数据的副本）以及 `age`，即自存入以来的时长。

| 成员 | 作用 |
|:--|:--|
| `get(key)` | 存储的快照及其存放时长；缺失或过期时为空 |
| `get_copy(key)` | 存储响应的一份拥有数据的副本及其存放时长，或为空。在运行中的 context 上，它会记住为该缓存返回的最后一个快照，因此同一键的重复命中可以跳过分片锁和共享引用计数。在 context 外则复制 `get` 的结果 |
| `put(key, value, ttl)` | 以 `min(ttl, options.ttl)` 存储 `value`。缓存禁用、`ttl` 不为正、正文大于 `max_object_bytes` 或条目大于所在分片的预算时忽略。替换同键条目；必要时淘汰 |
| `clear()` | 删除所有条目，统计保留。已经返回的响应仍然有效 |
| `statistics()` | 当前计数器 |

`clear` 或被替换的条目在下一次查找时生效；与 `clear` 竞争的一次未命中可能在之后再次存入其结果，同一键的并发未命中也不会合并。`get_copy` 为每个缓存、每个 context 保留一个快照，它可能在被淘汰后继续存在，直到该 context 上的下一次查找或 context 销毁；请一次性创建缓存及带缓存的服务，而不是每个请求创建一次。

### `cache_options`

```cpp
struct cache_options
{
    std::size_t max_bytes = 0;
    std::size_t max_entries = 1024;
    std::size_t max_object_bytes = std::size_t{1024} * 1024;
    std::chrono::seconds ttl{60};
    std::size_t shards = 16;
};
```

| 成员 | 含义 |
|:--|:--|
| `max_bytes` | 已存条目的预算，计入正文、键和头部字段。0 表示禁用缓存 |
| `max_entries` | 条目数；至少为 1 |
| `max_object_bytes` | 存储的最大正文 |
| `ttl` | 条目的最长生存时间；不得为负 |
| `shards` | 分片数，1 到 256（最多使用 `max_entries` 个）。预算和条目在分片间平均分配，因此键分布不均时总预算可能有一部分用不上 |

`max_bytes` 不是进程内存上限：slot 存储、分配器开销以及仍被进行中的响应或 `get_copy` 持有的快照都在此之外。

### `cache_statistics`

```cpp
struct cache_statistics
{
    std::uint64_t hits = 0, misses = 0, evictions = 0;
    std::size_t entries = 0, bytes = 0;
};
```

命中数（包括所有 context 上的 `get_copy` 命中，无论 context 是否已销毁）、未命中数、淘汰数、当前条目数和计入的字节数。计数器逐分片累加，因此在有流量时取得的样本不是一个原子快照。

## 监听地址与观测

`pace::http::parse_listen_endpoint` 接受 `127.0.0.1:8080`、`[::1]:8080` 等数字地址，不查询 DNS。输入无效时抛出 `std::invalid_argument`。

启动服务前，将 `<pace/gateway/observer.hpp>` 中的 `pace::gateway::observer` 共享指针传给 `http::app::observe`。每次运行都会保留观察器直到 worker 停止。传入 `nullptr` 可以为之后的运行关闭观测。`connection_counts` 用独立的原子计数器记录当前活跃的 TCP 和 QUIC 连接数，以及累计接受、拒绝和协议失败次数。

多个 worker 可以并发调用 `start(site, request)`。默认站点编号为 0，命名站点按注册顺序依次编号。需要保留的借用字段应在回调返回前复制，回调应避免阻塞。返回空指针可跳过请求，也可返回由该请求独占的 `request_observer`。重试时可能再次调用 `selected(prefix, index)`。对同一路由和从 0 开始的上游编号，返回同一份共享的 `pool_counts`，统计打开、空闲和累计新建的 HTTP/1 连接数。空闲连接计入打开数，并持有计数器直到关闭。

每份记录只完成一次。直连 HTTP/1.1 代理在下游写完或中断时调用
`finish_http1(request_outcome, http1_transfer)`，默认实现会转调 `finish(request_outcome)`。
重写前者可获取下游 TCP 已接受的最终响应字节数 `bytes_sent`，包含部分写入和响应头，不含 1xx。
`body_bytes_sent` 只统计正文，排除分块格式和尾部字段。`relayed` 标记是否已开始边读边发。
其他路径在处理函数退出时调用 `finish`。结果包含状态码（未观察到最终响应头时为 0）、是否复用连接和处理是否中止。
`cache_hit` 表示使用了缓存响应，`cache_miss` 表示查找时没有新鲜条目。绕过缓存或策略阻止使用命中结果时两者都为假。
处理完成无法保证客户端已收到数据。分发前解析失败不会创建请求记录。

### 响应写入报告

用 `app.observe_writes(sink)` 注册观测器时，每条非空记录只收到一次
`request_observer::complete(const request_report&) noexcept`。这个模式保留同步路由和代理直通路径。
它与 `app.observe` 共用一个设置，最后注册的模式生效。原有 `observe` 的通知时机保持不变。
`complete` 默认将直通代理结果交给 `finish_http1`，其余结果交给 `finish`。

- `started` 是 `start` 返回记录后的时间，`head_sent` 和 `finished` 分别记录最终响应头交付和写入结束或中断的时间。
  三个值都来自单调时钟。未交付完整响应头时，`head_sent` 保持默认值。一次合并写可以同时完成响应头和正文。
- `request_body_bytes` 统计缓冲请求的正文，HTTP/1 流式读取按实际消费量计，HTTP/2 和 HTTP/3 按收到的 DATA 计。
  `response_body_bytes` 只含正文，HEAD 和 304 为零。`response_bytes` 还包括最终响应头、协议分帧和尾字段。
  均不含 1xx 临时响应、TLS、TCP、QUIC 和独立控制流的开销。无法知道的值为空，例如部分写入失败且传输层未返回字节数。
- HTTP/1 等待 TCP 或 TLS 写入，HTTP/2 统计写入协议输出队列的帧，HTTP/3 等待 QUIC 接收流数据。
  队列交付成功不代表对端已收到。交付前流被重置或连接中断时，`outcome.aborted` 为真。
  `outcome.status` 包含异常回调替换的状态。保存请求副本不会推迟通知。
- `direct_http1` 表示 HTTP/1 代理直通路径，`relayed` 表示已启用有界中继。
  升级后的隧道数据不计作 HTTP 正文。返回空记录可跳过统计，日志回调不应阻塞工作线程。

## 错误

| 情况 | 结果 |
|:--|:--|
| 前缀不以 `/` 开头，或含 `?`、`#`、`\`、`%`、空格或控制字符 | 构造函数抛出 `std::invalid_argument` |
| `index` 或 `cache_control` 无效 | `static_files` 构造函数抛出 `std::invalid_argument` |
| 静态目录无法打开 | `static_files` 构造函数抛出 `std::system_error` |
| 没有上游、`max_connections` 为 0、`max_idle_connections > max_connections`、`timeout` 不为正、`idle_timeout` 或 `fail_timeout` 为负、已设置的 `stream_idle_timeout`、`stream_timeout`、`tunnel_idle_timeout` 或 `tunnel_timeout` 不为正、`forwarded` 不是枚举中的值、`trusted_proxies` 中有不是数字地址或 CIDR 网段的项 | `reverse_proxy` 构造函数抛出 `std::invalid_argument` |
| 上游 URL 无效、带查询串或片段、使用内置拨号时缺少 HTTPS 所需的 TLS 或主机名解析所需的 DNS | `reverse_proxy` 构造函数抛出 `std::invalid_argument` |
| `cache_options` 的 `shards` 为 0 或超过 256、`max_entries` 为 0 或 `ttl` 为负 | 构造函数抛出 `std::invalid_argument` |
| 静态请求：方法不对 / 路径不安全 / 文件不存在 / 文件超过 `max_file_bytes` | 405 / 400 / 404 / 500 响应 |
| 代理：路径含点号路径段、编码的斜杠、反斜杠或 NUL、`%u` 转义或非 UTF-8 的转义；上游协议无法表达的请求 | 400 响应 |
| 代理：冷却期之外没有上游还有容量 | 503 响应 |
| 代理：连接、TLS 或传输失败 | 502 响应 |
| 代理：上游响应格式错误、超过 `max_response_bytes`，或信息性响应无法转发 | 502 响应 |
| 代理：连接池中的连接被上游关闭，而请求不能安全重发 | 502 响应 |
| 代理：到达 `timeout` | 504 响应 |
| 代理：普通 `CONNECT` 或其他扩展 CONNECT 协议 | 501 或 405 响应 |
| 下游请求被取消 | 以 `std::system_error` 传播 |

截止时间只能打断处于等待中的操作，无法停止同步工作。

## 线程与并发

服务和缓存可以被任意数量的 worker context 共享。缓存内部已经同步；`clear_cache`、`cache_statistics` 以及 `response_cache` 的所有成员都可以从任意线程调用。代理的连接池、活动计数和轮询位置位于各个 context 中，从不共享，因此各项上限和负载均衡都按 worker 计。静态文件读取在服务该请求的 context 上同步进行。

## 生命周期与所有权

`static_files` 和 `reverse_proxy` 是指向共享状态的可复制句柄。`operator()` 返回的 task 持有服务的一个引用和请求，因此在请求进行中可以销毁服务对象。用过某个代理、或对某个缓存调用过 `get_copy` 的 context 会保留相应状态直到该 context 销毁：请配置一组固定的服务，而不是每个请求创建一个。`get` 返回的快照在被持有期间始终有效，与缓存无关。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `static_files_options::index` | `index.html` |
| `static_files_options::max_file_bytes` | 8 MiB |
| `static_files_options::allow_dotfiles` | `false` |
| `static_files_options::cache_control` | `no-cache` |
| `reverse_proxy_options::balance` | `round_robin` |
| `reverse_proxy_options::strip_prefix` | `true` |
| `reverse_proxy_options::max_connections` | 每个上游、每个 context 64 |
| `reverse_proxy_options::max_idle_connections` | 每个上游、每个 context 16 |
| `reverse_proxy_options::relay_threshold` | 0 |
| `reverse_proxy_options::relay_window` | 65536 |
| `reverse_proxy_options::http1_connection` | `http1_connection_policy::automatic` |
| `reverse_proxy_options::http1_response_headers` | `{}` |
| `reverse_proxy_options::request_headers` | `{}` |
| `reverse_proxy_options::response_headers` | `{}` |
| `reverse_proxy_options::max_response_bytes` | 8 MiB |
| `reverse_proxy_options::timeout` | 30 秒 |
| `reverse_proxy_options::idle_timeout` | 30 秒 |
| `reverse_proxy_options::fail_timeout` | 1 秒 |
| `reverse_proxy_options::max_tunnels` | 每个上游、每个 context 32 |
| `reverse_proxy_options::stream_idle_timeout` | 60 秒 |
| `reverse_proxy_options::tunnel_idle_timeout` | 5 分钟 |
| `reverse_proxy_options::stream_timeout`、`reverse_proxy_options::tunnel_timeout` | 为空（不限） |
| `reverse_proxy_options::upstream_tls` | 为空（系统根证书，开启验证） |
| `reverse_proxy_options::preserve_host` | `false`（使用上游地址） |
| `reverse_proxy_options::upstream_authority` | 空 |
| `reverse_proxy_options::forwarded` | `forwarded_headers::none`（移除入站转发字段，不添加） |
| `reverse_proxy_options::trusted_proxies` | 为空（不信任任何对端） |
| `cache_options::max_bytes` | 0（缓存禁用） |
| `cache_options::max_entries` | 1024 |
| `cache_options::max_object_bytes` | 1 MiB |
| `cache_options::ttl` | 60 秒 |
| `cache_options::shards` | 16 |
| 可缓存的代理目标长度 | 4096 字节 |

静态 ETag 使用的哈希改编自 [xxHash 0.8.3](https://github.com/Cyan4973/xxHash/tree/v0.8.3)（BSD-2-Clause），其版权与许可保留在 `src/gateway/content_hash.hpp` 中。它不引入任何依赖。

## 参见

- [HTTP/1 应用](../http1/app.zh.md)、[路由](../http/router.zh.md)、[HTTP/1 服务器](../http1/server.zh.md)
- [网关性能](../../performance/http-gateway.zh.md)
- 教程：[网关](../../tutorial/14-gateway.zh.md)、[worker 与线程](../../tutorial/08-workers-and-threads.zh.md)

## 共用 TCP 监听器

```cpp
struct gateway_options
{
    std::chrono::milliseconds accept_timeout{5000};
    http1::server_options http1{};
    http2::server_options http2{};             // with PACE_HAS_HTTP2
    const tls::config* tls = nullptr;          // with PACE_HAS_TLS
    std::optional<ech_frontend_options> ech{}; // with PACE_HAS_TLS
};

task<void> serve_gateway(tcp::listener& listener, http::handler handle, gateway_options options = {});
// With PACE_HAS_PROXY:
template <class Auth = proxy::authentication<proxy::no_auth>>
task<void> serve_gateway(
    tcp::listener& listener,
    http::handler handle,
    gateway_options options,
    proxy::server_options socks,
    Auth auth = Auth(proxy::no_auth{})
);
```

把已绑定的 `tcp::listener`、HTTP 处理器或路由器及 `gateway_options` 交给 `gateway::serve_gateway()`。
配置 `gateway_options::tls` 后可用 ALPN 提供 `h2` 和 `http/1.1`；明文 HTTP/2 使用先验知识前言。
探测阶段读到的字节全部交给协议引擎。`accept_timeout` 约束 PROXY 头部、协议识别、TLS 握手和首个 HTTP 请求头。
若 PROXY 截止时间更早，则以它为准。后续 HTTP/1 请求使用 `gateway_options::http1` 的超时（默认 `header_timeout` 为 60 秒，
它也会关闭空闲的 keep-alive 连接；`request_timeout` 为 5 分钟）。HTTP/2 连接使用 `gateway_options::http2`：其中的
`bounds`；`idle_timeout`（60 秒），没有打开的流超过这段时间后以 GOAWAY 关闭连接；以及 `request_timeout`（5 分钟），
重置请求未能完整到达的流。监听器和借用的 TLS 配置需在服务任务结束前保持有效。
可为协商出 `http/1.1` 的连接启用 TLS 早期数据。`h2` 会话恢复时，TLS 握手拒绝早期数据，HTTP/2 在连接建立后开始。
TLS 版本策略、凭据和 OCSP 响应由选中的 SNI 虚拟主机提供。

启用 `proxy = true` 时，可将 `proxy::server_options` 作为第四个参数，并按需传入认证策略（任意
`proxy::authentication_policy`，例如 `proxy::authentication<proxy::gss_method>`），策略类型决定是否执行开放中继检查。
除非 `allowed_commands` 启用 BIND 或 UDP ASSOCIATE，SOCKS5 服务端只处理 CONNECT。应用数据首字节为 `0x05` 时进入 SOCKS5，为 `0x16` 时进入
TLS，其余按明文 HTTP 解析。SOCKS5 的连接上限适用于整个监听器。在非回环地址监听时，需要配置认证、访问
策略或显式允许开放中继。[SOCKS5 参考](../proxy/README.zh.md)

## 分离模式 ECH

```cpp
struct ech_backend_route
{
    std::string host;
    tcp::endpoint endpoint;
    std::optional<proxy_protocol::version> proxy_protocol{};
};

struct ech_frontend_options
{
    tls::ech_keys keys;
    std::vector<ech_backend_route> backends;
    relay_options relay{.idle_timeout = std::chrono::minutes(5)};
};
```

启用 `tls = true` 后，用 `gateway_options::ech` 设置 ECH 密钥以及 `ech_backend_route` 条目。
前端按解密得到的内层 SNI 路由，解密失败时按外层 SNI 路由，有效端口为 443。独立的后端表沿用 HTTP
虚拟主机的匹配规则，包括名称规范化、后缀通配、精确匹配优先及可选端口。空模式指定默认后端；找不到后端时关闭连接。

每个条目指定数字 TCP 地址和可选的 PROXY 头部版本，地址可指向本进程或远端的 TLS 监听器。若后端为 PACE
HTTP/1.1 监听器，用 `gateway_options::tls` 借用 `tls::config`。接收 ClientHelloInner 的后端设置
`ech_backend = true`，且只接受可信前端的连接。请将公开名称指向提供相应证书和重试配置的 TLS 后端。前端
等待后端首批握手字节受接入截止时间约束，外层名称回退也遵守该限制。收到 HelloRetryRequest 后，
前置服务在解析第二个 ClientHello 前最多跳过 1 MiB 被拒绝的早期记录。开始转发加密流量后应用中继限制；默认情况下 `ech_frontend_options::relay` 在 5 分钟无流量后结束中继。
由后端和客户端协商 ALPN。
[TLS 参考](../tls/README.zh.md)

## HTTP/3 入口

将共用的 `http::router` 交给 `http3::serve()`，可通过 QUIC 提供相同的路径和虚拟主机配置。
如果请求 authority 与 QUIC SNI 指向不同的虚拟主机，路由器返回 421。流式 CONNECT 路由可使用
`body_writer::accept_tunnel()` 接受双工隧道。
[HTTP/3 参考](../http3/README.zh.md)

## CONNECT-UDP

将 `proxy::connect_udp(options)` 挂载到 HTTP 路由器，即可通过 HTTP/1.1 Upgrade 或 HTTP/2、HTTP/3 的扩展
CONNECT 转发 UDP。处理器在接受隧道前检查目标，调用配置的授权策略，并完成解析和 UDP 套接字绑定。
见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。
