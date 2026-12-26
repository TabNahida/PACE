<!-- source-hash: f66f49b8dbeb -->
# API 设计：简短的调用，明确的所有权

[English](api-design.md) · [原理阐释](README.zh.md)

PACE 在同一套机制之上提供两层 API。简短调用用一行代码覆盖常见场景：获取一个 URL、为几条路由提供服务、
把一个任务运行到结束。其下的显式 API（`io_context`、`task`、socket、listener、各协议的客户端与服务端）
保持公开、完整可用；简短调用是在它之上实现的，而不是与它并列的另一套。两层都不引入框架依赖、隐式的
worker 池、隐藏的全局上下文或宏 DSL。本页说明简短调用背后的取舍，以及每一项的代价。

## 直接调用及其协程形式

一次性的客户端调用（与对端通信并返回持有数据的结果：一个响应、一个数据报、一组地址）有一个以操作命名的阻塞形式，
以及一个同名、带 `async_` 前缀的协程形式：

| 阻塞形式，在普通线程上调用 | 协程形式，在上下文内调用 | 模块 |
|---|---|---|
| `http::get`、`http::post`、`http::fetch` | `http::async_get`、`http::async_post`、`http::async_fetch` | 统一 HTTP 客户端 |
| `http1::get`、`post`、`fetch`；`http2` 和 `http3` 中相同 | `http1::async_get`、`async_post`、`async_fetch`；`http2` 和 `http3` 中相同 | HTTP/1、HTTP/2、HTTP/3 |
| `tcp::exchange`、`udp::exchange` | `tcp::async_exchange`、`udp::async_exchange` | net |
| `dns::resolve` | `dns::async_resolve` | DNS |

阻塞形式在调用线程上创建一个上下文，把协程形式运行到结束，然后返回持有数据的结果；只需要一个响应的程序
完全不必接触反应器。它接受 `blocking_options`（`<pace/runtime/blocking.hpp>`），其中有取消令牌和默认 30 秒的
总截止时间，因为没有截止时间的阻塞调用可能让一个别无出路的线程永远挂起。在已经运行 PACE 上下文的线程上
调用阻塞形式会抛出 `std::logic_error`：在那里阻塞会卡住该反应器上的所有协程，所以协程形式是唯一正确的选择。
协程形式没有隐含的截止时间，它们从所在的操作边界继承取消和截止时间。

这个前缀恰好标记这种配对。一个自由的一次性调用即使暂时没有阻塞形式，也命名为 `async_<name>`，这样以后可以
增加阻塞的 `<name>` 而不必改名。有三类调用不带前缀，也永远不会有同名的阻塞形式：

- 绑定到上下文的对象的成员函数：流、listener、连接、客户端和解析器
  （`stream.read_some`、`connection.request`、`client.get`）；
- 返回这类对象而不是数据的自由函数，这类对象离开正在运行的上下文就毫无用处
  （`tcp::connect`、`tls::connect`、`udp::open`）；
- 运行时的等待与作用域（`sleep_for`、`yield`、`wait_for_signal`、`with_deadline`、`with_task_group`、`on`）。

因此，一个调用是否阻塞从名字上就能看出：不带前缀、返回数据的自由函数会阻塞；凡是返回 `task` 的调用，要么带
`async_` 前缀，要么属于上述三类之一。

URL 调用持有自己的参数，惰性解析 URL，并按构建配置选择 DNS 和 TLS：主机名需要 `dns = true`，`https` 需要
`tls = true`，数字地址的 `http` URL 在默认的包中即可使用。它们沿用显式 API 的协议限额，不增加重试、重定向、
cookie 或解压，因此行为与一次交换完全相同。参见[教程](../tutorial/02-http-client.zh.md)和
[客户端参考](../reference/http/clients.zh.md)。

## 一次性入口

`pace::run(factory)`（`<pace/runtime/run.hpp>`）在调用线程上创建一个上下文，运行 factory 返回的任务，
任务结束时停止上下文，并返回任务的值：

```cpp
const auto response = pace::run([](pace::io_context& io) {
    return pace::http1::async_get(io, pace::tcp::endpoint{"127.0.0.1", 8080}, "/health");
});
```

没有它，每个程序都要重复同样的脚手架：构造上下文，spawn 一个把结果存到某处并停止上下文的任务，运行上下文，
最后重新抛出保存下来的异常。`run` 正好做这些，不多也不少。上下文仍然显式传入，所以 factory 里的代码与在
runtime worker 上运行的代码完全相同。factory 在关闭完成之前一直被持有，因此在这里使用带捕获的协程 lambda
是安全的；如果直接调用它，捕获就会悬空。代价是入口多一层包装协程，而不是多一个线程。入口任务完成时会取消
后台根任务；这不是对所有已 spawn 任务的结构化等待。需要等待并发工作时使用
[任务组](../reference/runtime/structured-concurrency.zh.md)；应用的生命周期有要求时，使用显式的上下文和 listener。

## 普通 handler 与异步 handler

不需要等待的 handler 应当是普通函数。`http::make_handler` 和 `http::router`（`<pace/http/router.hpp>`）
都能把 `response(request)` 和 `task<response>(request)` 形式的可调用对象（带或不带 `request` 参数）适配成
`http::handler`，即 HTTP/1、HTTP/2 和 HTTP/3 共用的同一个 handler 类。流式可调用对象
`task<void>(request, body_reader&, body_writer&)`、router 以及带 `as_handler()` 的服务也转换成这个类。`handler`
是 PACE 自己的类而不是 `std::function`：它随身携带 router 的流式路由，因此无论 router 以何种方式传入，服务端都能
找到它们；这个类也能在 1.x 中扩展，而不改变哪些东西可以转换成它。函数指针和可平凡复制的空可调用对象在每次调用时
复制，因此最常见的无状态 lambda 对整个 handler 只需一次分配。有状态的可调用对象通过共享存储持有：挂起中的调用在
router 销毁后依然存活（包括只能移动的捕获），handler 的各个副本看到的是同一份状态。这份状态会在多个 worker
上下文之间共享，需要由应用同步。router 的副本共享只读的路由表，注册时才分离出自己的一份，因此服务端可以为
每个接受的连接复制 handler，而不必复制路由。

router 先按大小写匹配路径，再匹配方法。它自行回答 404 和 405（带 `Allow`），未注册 HEAD 时回退到 GET。
字面路径按哈希索引分组，每组保存该路径的方法，以额外的存储空间换取直接查找。只有字面路径未命中才检查模式。
参数和末尾通配路径在注册时为固定前缀建立索引，并编译剩余路径段。可选的 RE2 支持内嵌参数约束和显式正则路由。
没有路径匹配时，`mount()` 选择按路径段匹配的最长前缀。三种 HTTP 服务端共用 handler 类型，URL 规范化由应用处理。

## 不需要控制时，少声明一个 listener

`http1::serve(io, endpoint, handler)` 自己持有 HTTP/1 listener。绑定发生在任务启动时，因此绑定错误会像其他
失败一样经由协程传播。`http1::app`（`<pace/http1.hpp>`）更进一步：它收集路由、挂载目录和代理，
`run(port)` 在调用线程上提供服务，只给端口时绑定回环地址。它在开始服务时快照路由，不安装信号处理器，也不创建
worker 线程；`run_workers` 是显式启用“每个 worker 一个 listener”的入口。

需要立即得到绑定结果、查询端口 0 分配到的端口、使用 TLS，或单独停止接收新连接时，请使用 `serve(listener, …)` 重载。
每个 `serve` 和 `serve_connection` 都把所属版本的 `server_options` 作为最后一个参数，默认值是有限的：HTTP/1 会关闭
60 秒内没有收到下一个请求头的连接，并把每个请求限制在 5 分钟内；HTTP/2 和 HTTP/3 会关闭 60 秒没有打开流的连接，
并重置 5 分钟内没有完整到达的请求。更短的入口不提供信号处理，也不提供连接的优雅排空；
[优雅关闭](../tutorial/09-graceful-shutdown.zh.md)演示了如何用显式 API 实现这两者。教程循序渐进地讲解两种
形式及其生命周期限制：[学习路线](../tutorial/README.zh.md)。

处理流式请求时，路由器会在解出请求头后选择处理器。应用通过 `body_reader` 按需读取，在请求正文仍在到达时即可用
`body_writer` 开始响应；二者都是不透明的类，只在一次调用期间有效。同一 context 上的客户端调用可按源复用连接。
[路由器](../reference/http/router.zh.md) · [客户端](../reference/http/clients.zh.md)

HTTP 正文是 `std::string`：一段不透明的八位字节串，可以容纳任意字节，而不只是文本。文本正文无需转换，
`pace::as_bytes(response.body)` 可以不经复制地把二进制正文视为 `std::span<const std::byte>`。不属于 HTTP 正文的
二进制数据使用 `std::byte`：二进制 WebSocket 消息是 `std::vector<std::byte>`（文本消息是 `std::string`），HTTP
Datagram 的载荷也是字节。

## 命名空间

每个模块有一个以它命名的命名空间；同一个名字在声明了它的每种构建中含义都相同。

| 命名空间 | 内容 | 头文件、模块 |
|---|---|---|
| `pace` | 运行时，以及所有模块共用的名字 | `<pace/runtime.hpp>`、`pace.runtime` |
| `pace::tcp`、`pace::udp`、`pace::tls`、`pace::quic`、`pace::dns`、`pace::proxy`、`pace::websocket` 等 | 各自一个协议 | `<pace/net.hpp>`、`<pace/tls.hpp>` 等 |
| `pace::http` | 所有 HTTP 版本共用的部分：消息、头部、handler、路由器，统一客户端和它的 URL 调用 `http::get`、`post`、`fetch` 及其 `async_` 形式，以及多协议服务器 `http::app` | `<pace/http.hpp>`（`pace.http`）、`<pace/http_client.hpp>`（`pace.http_client`）、`<pace/http/app.hpp>`（`pace.gateway`） |
| `pace::http1`、`pace::http2`、`pace::http3` | 各自一个 HTTP 版本：它的 `limits`、客户端与服务端选项、连接、`serve` 与 `serve_connection`，以及接受该版本限制的 URL 调用 | `<pace/http1.hpp>`、`<pace/http2.hpp>`、`<pace/http3.hpp>` |
| `pace::gateway` | 网关服务：`static_files`、`reverse_proxy`、`response_cache` 以及共用监听器 `serve_gateway` | `<pace/gateway.hpp>`、`pace.gateway` |

只要构建中有统一客户端，`http::get(url)` 的声明就完全相同：它用 `pool_options{}.version` 发送一个请求（构建了
HTTP/1.1 时用 HTTP/1.1，同时构建了 HTTP/2 时在 `https://` 上提供 HTTP/2；否则用 HTTP/2，再否则用 HTTP/3），不接受协议限制参数。
`http1::get(url, wait, limits, options)` 以及 HTTP/2、HTTP/3 中的对应调用显式选择版本。`http1::app` 是小型 HTTP/1 应用，它的 `mount` 和 `proxy` 挂载 `gateway::static_files` 与 `gateway::reverse_proxy`。
`http::app` 用一份配置提供构建中所有的 HTTP 版本，因此位于 `pace::http`；它声明在 `<pace/http/app.hpp>`，由实现它的库所对应的模块
`pace.gateway` 导出，没有 TLS、HTTP/2 或 HTTP/3 模块的构建中也就没有相应的部分。

头文件必须声明的实现辅助位于所属模块的 `detail` 命名空间（`pace::detail`、`pace::http::detail` 等）；见[兼容性](#兼容性)。

## 命名

PACE 的命名方式与标准库一致：处处使用 `lower_case`，模板参数使用 `CamelCase`。每个协议有自己的命名空间
（`pace::tcp`、`pace::tls`、`pace::http2`……），`pace::` 本身容纳运行时以及所有模块共用的名字。此外：

- **端点与角色。** 已连接的对象提供 `local_endpoint()` 和 `remote_endpoint()`。对象在协议中扮演哪一端是它的
  `role`（`role::client`、`role::server`）。
- **配置。** 配置行为的结构体叫 `*_options`。`limits` 只用于纯粹的接收上限，即对端可以施压的大小、数量与速率。
  `tls::config` 保留原名。每个 HTTP 版本都有自己的 `limits`、由其一次性调用作为最后一个参数接受的
  `client_options`，以及由其服务端作为最后一个参数接受的 `server_options`（其中以 `bounds` 持有 `limits`）。
- **取消。** 无论在标识符还是行文中，拼写都是 "cancel"、"cancelled"、"cancellation"；只有标准库的
  `std::errc::operation_canceled` 例外。`cancellation_source` 用 `request_cancellation()`（或
  `request_timeout()`）取消，并用 `token()` 发放令牌；`cancellation_token` 提供 `can_be_cancelled()`、
  `cancelled()`、`error()` 和 `expires()`，以及 `throw_if_cancelled()`；`cancellation_registration` 或
  `io_context::on_cancel` 订阅令牌。有挂起工作的对象有一个 `cancel()` 成员。
- **枚举的文本形式。** 有文本形式的枚举在它自己的命名空间中提供 `std::string_view to_string(E) noexcept`，
  通过实参依赖查找找到：`to_string(io.backend())`。
- **参数顺序。** 边界辅助函数先接受边界附加的东西，最后接受工作本身：
  `with_options(options, work)`、`with_deadline(when, work)`、`with_cancellation(token, work)`、
  `with_task_group(options, factory)`、`on(context, factory)`。自己执行工作的调用把选项放在最后，并带默认值：
  `blocking_call(factory, options)`、`tcp::exchange(peer, request, size, options)`。

## 选项、时长与大小

选项是带公开字段的聚合体，用指派初始化器设置（`{.timeout = 5s}`）；没有 setter 类。字段按用途分组并保持相对
顺序，因此指派初始化器可以继续编译；不支持按位置初始化，因为后续的 1.x 版本可能在任意位置增加字段。只在某个可选
模块存在时才有的字段（例如 `http::pool_options` 的 HTTP/3 成员）在不含该模块的构建中不存在：在那里写出它会编译失败，
而绝不会悄悄变成别的含义。

选项结构体从不持有引用。操作只借用的大型配置（`tls::config`、`proxy::chain`、`quic::transport_options`）是
`const T*` 字段：空指针选择文档规定的默认值，对象必须比操作活得更久。连接池、listener、服务端这类长期存在的
对象会复制或持有自己要保留的东西。唯一没有空状态的借用字段是 `proxy::connect_options::proxy`，即代理版 `connect`
重载的路由：它是 `std::reference_wrapper<const proxy::chain>`，可以赋值，只能绑定具名的链（临时对象无法编译），并且没有
默认值，因此 `tcp::connect(endpoint, {})` 仍选择直连重载。

服务端对每个请求调用的策略回调（`proxy::server_options::authorize`、CONNECT-UDP 的 `authenticate`、密码检查）是
`proxy::policy_callback`：可接受普通函数，也可接受返回 `task<T>` 的协程，因此策略可以等待数据库或限速器而不阻塞反应器。
以类型表示的定制点（QUIC 策略、SOCKS 认证策略）由公开的概念和指出缺失成员的 `static_assert` 检查，从不悄悄回退到默认值。
误用的定制点以一条点名该要求的消息失败，而不是 PACE 内部深处的错误；与其他重载同名的函数则保留约束，以便 `requires`
表达式可以测试它们。[定制点](../reference/customization-points.zh.md)列出了每个定制点及其最小实现。

PACE 只有一个进程级设置：`dns::set_default_servers`，它为进程中所有解析器替换平台的 DNS 服务器（Android 不向原生代码
提供这些服务器）。其他一切都按对象配置。

时长使用 `std::chrono` 类型，名字不带单位后缀（是 `timeout`，而不是 `timeout_ms`）。“无限制”或“禁用”用空的
`std::optional<duration>` 表示；零或负的时长从不表示无限制，必须为正的时长会以 `std::invalid_argument` 拒绝。
大小与数量是带有限默认值的 `std::size_t`，0 同样从不表示无限制。

协程形式没有隐含的截止时间，也没有带默认值的超时参数：由外层边界（`with_deadline`、`with_options`）约束它们；
当协议需要自己的握手超时时，使用一个显式的可选字段（`quic::transport_options::handshake_timeout`，QUIC 监听器
也对它接受的每个连接应用该值）。阻塞调用接受 `blocking_options`，预算为 30 秒，
`channel::blocking_send` 也是如此。服务端则在另一个方向上是例外：它们的请求、空闲和隧道限额默认取有限值，
因为这些是针对对端的策略，而不是对调用方的截止时间。

优雅关闭接受一个**逗留时间**（linger），它同样不是截止时间。TCP、TLS、代理与 WebSocket 流
以及 HTTP/2 连接的 `close_gracefully`，还有 HTTP/1 客户端的 `graceful` 关闭策略（`http1::client_options::close_linger`、
`http::pool_options::h1_close_linger`），都接受一个 `std::chrono::milliseconds` 类型、默认 100 ms 的逗留时间：
关闭在放弃等待并直接关闭之前，最多等待对端完成它那一半关闭握手这么久。达到它是正常完成而不是错误（WebSocket 以
`false` 报告），因此协议可以体面地完成关闭，而无需调用方选择截止时间；为零时发送本端关闭而不等待，为负数时抛出
`std::invalid_argument`。外层边界仍然约束整个调用。QUIC 与 HTTP/3 不接受逗留时间：QUIC 的关闭期由协议本身规定。（`relay_options::linger`
是另一种上限：一个方向结束后，中继让另一个方向保持打开多久；它与其他限额一样是可选时长。）

## awaiter 与 `[[nodiscard]]`

返回 awaiter 的函数（`sleep_for`、`yield`、`wait_readable`、`channel::send`、`signal_set::wait`……）返回一个
不透明类型：唯一受支持的用法是立即在它所属的上下文上 `co_await` 返回的对象。它的成员、构造函数和布局不属于
API，promise 类型的成员也不属于。任务和 join handle 通过等待来消耗，因此只能等待右值：
`co_await std::move(work)`。

`[[nodiscard]]` 标记 awaiter 类型、`task`、各种句柄（`join_handle`、`timer_handle`……）、结果与错误码、工厂函数、
校验结果以及非 void 的 `const` 访问器。因此忘记 `co_await` 或忽略状态会产生警告。有意丢弃时写 `(void)`，例如
一个其子任务反正会由任务组 join 的 `join_handle`，或 `overflow_policy::drop_oldest` 下的 `try_send` 状态。

## 兼容性

**PACE 1.x 的次版本和补丁版本都保持源码向后兼容。** 使用较早 1.x 版本中有文档说明的公开 API 的代码，
可以在之后的 1.x 版本上重新编译，并保留文档约定的行为。破坏性变更留到 2.0，计划移除的名字会先标记为 `[[deprecated]]`。

**不承诺 ABI**。类布局、内联函数和符号在任何版本中都可能改变，静态库和包按版本构建：请用应用所链接的 PACE
版本重新构建应用。

公开 API 是具名模块导出的内容（`import pace.<module>;`，由
[`modules/exports.json`](https://github.com/TabNahida/PACE/blob/main/modules/exports.json) 生成），以及这些类型中
有文档说明的成员。头文件不得不声明更多内容，下面这些名字即使 `#include` 能看到，也不是公开的：

- `detail` 命名空间（`pace::detail`、`pace::crypto::detail`……）中的一切；
- `*_access` 结构体，以及任何标明为实现支持的内容；
- awaiter 和 promise 类型的成员；
- PACE 头文件包含了哪些其他头文件。

CI 让两者保持一致：公开头文件中某个命名空间作用域的名字既未导出、又不属于前两类时，`scripts/check_exports.py`
就会失败。

内部名字可能随时变化。1.x 可以增加重载、默认实参、成员、枚举项和选项字段。建议按字段名初始化选项，
需要选定特定重载时显式写出参数类型。依赖聚合类型的成员总数、自行声明 PACE 名字或未指定类型就获取函数地址的代码
可能需要调整。[1.3 升级指南](../migration/1.2-to-1.3.zh.md) 给出了泛型 HTTP 处理器的例子。
