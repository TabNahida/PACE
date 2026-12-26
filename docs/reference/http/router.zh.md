<!-- source-hash: 8c10ecd6ad41 -->
# HTTP 路由

[English](router.md) · [HTTP](README.zh.md)

## 概述

`make_handler` 把普通的可调用对象转换为 [`http::handler`](README.zh.md#handler)，`router` 按方法和路径（也可以按虚拟主机）把请求分派给这类处理器。两者都可用于 HTTP/1、HTTP/2 和 HTTP/3 服务器。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http.hpp>`（内容在 `<pace/http/router.hpp>`） | 始终包含 |

`<pace/http1.hpp>` 也包含它。路由支持字面路径、命名参数和末尾通配符，还可选用 RE2。路由器保留原始转义，不提供中间件或自动应答 `OPTIONS`。该头文件还在 `pace::http::detail` 中声明了 `handler`、`make_handler`、`router` 和各服务器所需的实现辅助，这些名字不属于 API。

## 概要

```cpp
#include <pace/http.hpp>
#include <pace/http1.hpp>

pace::http::router make_routes()
{
    pace::http::router routes;
    routes.get("/health", [] { return pace::http::text("ok\n"); });
    routes.post(
        "/echo",
        [](pace::http::request request) -> pace::task<pace::http::response>
        { co_return pace::http::response{.body = std::move(request.body)}; }
    );
    routes.add("DELETE", "/items", [](pace::http::request) { return pace::http::response{.status = 204}; });
    return routes;
}

pace::task<void> serve(pace::tcp::listener& listener)
{
    co_await pace::http1::serve(listener, make_routes());
}
```

## 类型

### `router`

```cpp
struct router_options
{
    bool dynamic = false;
};

class router
{
public:
    router() = default;
    explicit router(router_options options);
    router snapshot() const;
    void publish(router replacement);
    void update(const std::function<void(router&)>& edit);
    bool remove(std::string_view method, std::string_view path);
    bool unmount(std::string_view prefix);
    bool remove_host(std::string_view pattern);
    router& host(std::string_view pattern, router routes);
    template <class Function>
    router& add(std::string method, std::string path, Function&& function);
    template <class Function>
    router& get(std::string path, Function&& function);
    template <class Function>
    router& post(std::string path, Function&& function);
    template <class Function>
    router& mount(std::string prefix, Function&& function);

    task<response> operator()(request incoming) const;
};
```

`router` 本身就是处理器：它可以转换为 `http::handler`，因此能传给任何 `serve` 函数。无论直接传入还是装在 `http::handler` 中，它的流式路由都保持流式；而调用路由器的 lambda 则是缓冲式处理器。默认构造的路由器对所有请求应答 404。

| 成员 | 作用 |
|:--|:--|
| `host(pattern, routes)` | 为精确的 authority 或 `*.example.com` 这样的通配模式（可带端口）注册路由表 `routes`，见[虚拟主机](#虚拟主机)。返回 `*this` |
| `add(method, path, function)` | 为方法和字面路径或[模式路径](#reserved-characters)注册 `function`。返回 `*this` |
| `get(path, function)` | `add("GET", path, function)` |
| `post(path, function)` | `add("POST", path, function)` |
| `mount(prefix, function)` | 为 `prefix` 之下的所有路径、所有方法注册 `function` |
| `operator()(request)` | 分派一个请求，返回所选处理器的 task |

`function` 经由 [`make_handler`](#make_handler) 适配，要求相同：缓冲式或流式可调用对象、路由器、带 `as_handler()` 的服务，或 `http::handler`。

**注册规则。** `method` 必须是非空的 HTTP token；`path` 必须以 `/` 开头，且不含空格、控制字符、`?`、`#` 或 `\`。同一方法和路径重复注册会抛出异常。挂载前缀必须以 `/` 开头，且不含空格、控制字符、`?`、`#` 或 `\`；末尾的斜杠会被去掉，所以 `/static/` 与 `/static` 是同一个前缀，重复挂载同一前缀会抛出异常。

<a id="reserved-characters"></a>
**路径参数。** `/users/:id` 和 `/users/{id}` 都匹配一个非空路径段。收到 `/users/42` 时，`req.path_param("id")` 返回 `"42"`。参数名必须符合 `[A-Za-z_][A-Za-z0-9_]*`，同一模式内不能重名。两个模式同时匹配时，从左到右第一个不同的路径段以字面量优先。同一方法下，形状相同的路径即使参数名不同也不能重复注册。段内的 `:` 和 `*` 是普通字符。

**末尾通配符。** 注册 `/files/*` 后，请求 `/files/a/b?download=1` 时，`req.path_param("*")` 返回 `"a/b"`。星号前的斜杠必须存在。`/files/` 匹配空尾段，`/files` 和 `/filesx/a` 均不匹配。连续斜杠和百分号转义原样保留。用 `/*` 可覆盖根路径，也可用 `/users/:id/files/*` 同时捕获 `id` 和剩余路径（第 2 个捕获值）。通配符必须独占最后一段，`/*name` 和 `/*/more` 均无效。多个通配模式同时命中时，从左到右优先选择字面段，其次是命名参数，最后才是 `*`。`mount` 仍然只接受字面前缀。

**可选 RE2。** 源码构建时执行 `xmake f --http_regex=y` 可启用 `PACE_HAS_HTTP_REGEX`，默认无需正则库。路由器提供 `router.add_regex(method, pattern, fn)` 和 `router.get_regex(pattern, fn)`，app 和 site 提供 `route_regex` 和 `get_regex`。例如 `R"(/files/(?P<name>.+))"` 可以从 `/files/a/b` 捕获 `a/b`。正则在注册时编译，按注册顺序使用 RE2 字节模式匹配整条路径，非法表达式抛出 `std::invalid_argument`。普通路由中的点始终按字面匹配。

**内嵌正则。** 启用 RE2 后，router、app 和 site 的 `get`、`post` 以及指定方法的注册接口都可使用 `{name:regex}`。
例如 `/users/{id:[0-9]{2,4}}/avatar` 将两到四位数字绑定到 `id`。对 `/v{ver:[0-9]+}/file-{name:[^/]+}.json`，请求 `/v2/file-abc.json` 得到 `ver` 为 `2`，`name` 为 `abc`。

每个约束只完整匹配单个路径段内的非空内容。每段最多一个约束，两侧可加字面前后缀。不同段可以混用约束、普通参数和末尾通配符。捕获按路由参数顺序编号，约束内部的括号不占编号。若需跨斜杠匹配或单独读取正则分组，请用 `get_regex`。

注册时只编译一次。解析闭合花括号时会识别 `{2,4}` 等量词、`[^{}]` 等字符类、转义花括号和 `\Q...\E` 引用文本。例如 `R"(/literal/{id:\{[0-9]+\}})"` 匹配花括号包围的数字。匹配使用原始路径，编码的花括号保持编码。约束无效或未启用 RE2 时，注册会抛出 `std::invalid_argument`。

**固定两端，只对中间部分做正则匹配。** 匹配一个普通路径段时，默认构建就能用 `/users/:id/avatar`。若要限定 ID 为数字，router、app 和 site 都可用 `get_regex("/users/", R"((?P<id>[0-9]+))", "/avatar", fn)`。
指定其他方法时，router 使用 `add_regex(method, prefix, pattern, suffix, fn)`，app 和 site 使用 `route_regex(method, prefix, pattern, suffix, fn)`。

前后缀按字面匹配，可以为空，两者不能重叠。非空前缀必须以 `/` 开头。路由器先检查两端，再交给 RE2 完整匹配中间的内容。锚点也以中间部分为准。对于 `/users/42/avatar?v=1`，序号 0 返回 `/users/42/avatar`，命名捕获 `id` 返回 `42`。内嵌约束和两种显式正则写法共同按注册顺序决定优先级。

各类模式路由都可使用 `req.path_param("name")` 按名取值，或通过 `req.path_capture(1)` 从 1 开始按序号取值。序号 0 表示完整匹配路径。参数不存在或捕获组未匹配时返回空视图。请在修改或移动 `req.target` 前读取视图。保存的请求副本在路由器销毁后仍可读取捕获值，使用时应从副本重新获取视图。匹配时排除查询串，保留 `%2F` 等原始转义。

服务端的缓冲 handler 只读访问请求时，借用匹配的路径段或通配规则，直至 handler 完成，期间可以挂起协程。复制或移出请求会保留规则的所有权。显式 RE2 捕获组的名称和偏移量由各个请求独立保存。

**匹配。** 匹配时忽略请求目标中的查询串（从第一个 `?` 开始），但处理器收到的目标保持原样。方法和路径逐字节、区分大小写地比较；百分号转义不会被解码，因此 `/%68ello` 不匹配 `/hello`。对于一个请求：

1. 先选路径，优先级依次为字面路径、参数路径、末尾通配路径、正则路由（含内嵌约束）。选定路径后运行对应方法的处理器。`/*` 会遮住所有正则路由。如需在正则也未命中后兜底，请用 `mount("/", fn)`。
2. 对 `HEAD` 请求，如果该路径没有 `HEAD` 路由，就运行该路径的 `GET` 路由。处理器看到的方法是 `HEAD`；协议层写出响应头并丢弃正文。
3. 如果没有路由匹配请求路径，就运行前缀匹配最长的挂载。前缀按完整路径段匹配：`/api` 匹配 `/api` 和 `/api/x`，不匹配 `/apix`。前缀 `/` 匹配所有路径。挂载的处理器收到完整的、未裁剪的目标。
4. 如果既没有路由也没有挂载匹配，应答 404，正文为 `Not Found\n`。
5. 如果该路径有路由但没有这个方法的，应答 405，正文为 `Method Not Allowed\n`，并带 `Allow` 字段，按注册顺序列出该路径的方法；没有显式 `HEAD` 路由时，在 `GET` 之后补上 `HEAD`。

路径匹配但方法不匹配时直接返回 405，不会继续尝试其他路径或挂载。

**静态副本。** 默认模式下，副本共享同一张路由表。在副本上第一次注册时，该副本会得到自己的表，所以在副本上添加的路由不会改变原路由器。可调用对象本身仍在副本之间共享。服务器会为每个连接复制一次处理器，共享路由表使这次复制无需分配内存。

## 函数

### `make_handler`

```cpp
template <class Function>
[[nodiscard]] handler make_handler(Function&& function);
```

把 `function` 适配为 `http::handler`；`make_handler(f)` 与 `http::handler(f)` 相同，后者也可以隐式转换。`function` 是以下之一：

- 缓冲式可调用对象，调用时要么传入 `request`，要么不传参数（两者都可行时使用传入请求的形式）。返回类型必须恰好是 `response` 或 `task<response>`，否则由 `static_assert` 报编译错误。
- 流式可调用对象 `task<void>(request, body_reader&, body_writer&)`，见[边读请求边写响应](#边读请求边写响应)。
- `router`，其中的流式路由保持流式。
- 已有的 `http::handler`，原样返回。

缓冲和流式 handler 都可用 `const http::request&` 读取请求。同时提供只读引用和 `http::request&&` 重载时，适配器优先选择只读引用。`[](auto&& req)` 等泛型引用默认收到常量引用，引用有效期到 handler 完成为止。如需独立保存请求，使用 `auto saved = req;` 复制，再从 `saved` 获取视图。按值接收 `http::request` 或显式接收 `http::request&&` 时仍可移动正文。右值引用本身不会延长请求生命周期，需要留存时请把请求移入自有存储。

适配器接管可调用对象的所有权，包括带有只能移动的捕获对象的可调用对象。所得处理器的各个副本共享这一个可调用对象。即使处理器或路由器被销毁，调用的 task 也会从创建起一直持有可调用对象，直至调用完成。通过引用捕获的对象必须比服务器活得更久。

调用是惰性的：`function` 在返回的 task 第一次恢复时才运行，它抛出的异常保存在 task 中，并在 `co_await` 时重新抛出。返回 `response` 的函数在服务器的事件循环上同步运行，不得阻塞。

带有 `const` 成员 `as_handler()` 且该成员返回 `http::handler` 的服务（例如 [`gateway::reverse_proxy`](../gateway/README.zh.md#reverse_proxy)）通过调用该成员完成适配，因此挂载后仍保留它的流式与隧道路径。

包装另一个处理器的可调用对象（例如用于日志或认证）本身是缓冲式可调用对象：即使被包装的处理器是流式的，经过它的请求和响应也会被缓冲。要保持流式，请把流式处理器直接注册到路由器上。

## 错误

| 情况 | 结果 |
|:--|:--|
| 方法、路径或前缀无效（包括无效的[参数语法](#reserved-characters)），路由或挂载重复 | `add`/`get`/`post`/`mount` 抛出 `std::invalid_argument`；路由器保持不变 |
| 可调用对象的返回类型不对 | 编译错误 |
| 所选处理器抛出异常 | 从返回的 task 中传播出去。尚未发送响应头时，服务器应答 500 |
| 没有匹配 | 404 或 405 响应，而不是异常 |

## `router_options`

默认的 `http::router` 使用静态路由。1.3.4 起，构造时指定 `{.dynamic = true}` 可以在服务期间增删路由。
两种模式都可以直接传给服务器，也可以通过 `router::mount` 或应用的 `mount_routes` 挂载。
挂载保留完整路径，外层路由仍按原优先级匹配。

```cpp
#include <pace/http/app.hpp>

pace::http::router install_routes(pace::http::app& app)
{
    pace::http::router routes({.dynamic = true});
    app.mount_routes("/api", routes);
    routes.get("/api/status", [] { return pace::http::text("ready"); });
    return routes;
}

void refresh_items(pace::http::router& routes)
{
    routes.update([](pace::http::router& next) {
        next.remove("GET", "/api/items/:id");
        next.get("/api/items/:id", [](const pace::http::request& req) {
            return pace::http::text(std::string(req.path_param("id")));
        });
    });
}
```

- 动态路由的副本共享更新。直接调用 `get`、`post`、`add`、`mount`、`host` 和相应的删除接口时，每次成功修改都会单独发布。
  批量导入或替换已有路径时，建议调用一次 `update`，减少重复复制并避免暴露中间状态。
- `update(edit)` 在静态副本上同步执行回调，正常返回时一次提交。异常会向调用方传播，原表保持不变。
  不要保存回调收到的引用。动态模式会串行处理写操作，递归修改同一个动态路由会抛出 `std::logic_error`。
  处理器捕获的共享状态由应用管理，回滚只涉及路由表。
- `snapshot()` 返回当前表的静态副本。已挂载的动态子路由继续共享更新。
  `publish(router)` 用传入表的快照整体替换当前表，保留接收方的模式，可能覆盖其他写入者的改动。并发增量修改使用 `update`。
- `router::remove(method, path)` 按显式方法和路径形状删除，`:id` 和 `{name}` 等价。删除隐式的 HEAD 不会影响 GET。
  显式 RE2 路由用 `remove_regex(method, pattern)` 或 `remove_regex(method, prefix, pattern, suffix)`。
  `unmount(prefix)` 和 `remove_host(pattern)` 分别删除挂载和虚拟主机。找到并删除时返回 `true`，没有匹配项返回 `false`。
- 动态模式下，每个 worker 在请求头选路时检查版本，仅在版本变化后刷新本地只读快照。已有 HTTP/1 连接的下一次请求和 HTTP/2、HTTP/3 的新流可见新表。
  正在上传、等待或流式传输的请求继续使用原表。空闲 worker 最多保留上次使用的那一版，直到下次选路或上下文销毁。
  避免把表直接或间接挂载到自身。

## 线程与并发

普通 `router` 在交给服务器之前完成注册。不要并发修改正在使用的同一个对象。需要在线更新时，在启动前挂载开启动态更新的 `router`，通过它发布新表。分派本身只读取路由表，因此同一路由器的多个副本可以在不同工作线程上并发分派。处理器在这些线程之间共享，它们持有或捕获的任何状态都必须由应用自行同步。

## 生命周期与所有权

路由器拥有它的路由和适配后的可调用对象，副本之间共享。按值接收路由器的服务器持有自己的副本，销毁原路由器不会影响服务器。原路由器后续的修改仅在动态模式下对服务器可见。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| 字面路径查找 | 只有一条路径时直接比较，否则用原始路径视图查哈希表，再扫描命中路径的方法 |
| 参数和通配路径查找 | 注册时把前缀长度降序存入连续数组。查找时跳过超出请求长度的项，前缀命中后只检查后缀 |
| 正则查找 | 按固定前缀筛选，再检查候选路径。无固定前缀的正则可能需要全部尝试 |
| 挂载查找 | 线性扫描挂载，仅在没有路由匹配路径时进行 |
| 空路由器的默认响应 | 404 `Not Found\n` |
| `get` / `post` 的方法 | `GET` / `POST` |

## 虚拟主机

为每个主机构建路径路由表，再用 `routes.host(pattern, paths)` 注册。模式可以是 ASCII 域名、IP 字面量或
`*.example.com` 这样的通配域名后缀。IPv6 地址使用方括号。模式可加 `:port` 限定端口。比较时忽略 ASCII
大小写和一个末尾点号。请求未写端口时按 scheme 的默认端口匹配，未写端口的模式匹配任意端口。

精确主机优先于通配主机。多个通配模式命中时选最长后缀，且至少需要一个下级标签。同一主机模式下，显式端口
匹配时优先。外层路由器直接注册的路由组成默认表。每个请求只在选中的主机内匹配路径。

HTTP/1 使用 `Host`，多路复用服务端使用请求头中的 authority。请求到达路由器后，缺少或无效的 authority 得到
400。没有匹配主机且没有默认表时，加密连接得到 421，明文连接得到 404。HTTP/2 和 HTTP/3 还会按各自协议检查
伪字段和消息格式。

对于 HTTP/1 的绝对形式请求目标，路由器用 URI 的 authority 和 scheme 的默认端口选择虚拟主机，
用路径匹配路由，并将路径和查询串传给处理器。

在 TCP TLS 监听器上，用 `tls::add_server_name` 按相同的域名模式配置证书配置。SNI 只包含域名，
不携带端口。请求 authority 与 TLS 名称选中不同虚拟主机时，路由器返回 421。各协议的请求头都通过
[`request.connection`](README.zh.md#connection_info) 提供连接信息。[TLS SNI 路由](../tls/README.zh.md)

普通 CONNECT 的 authority 指定隧道目标。存在 TLS SNI 时，路由器用 SNI 和监听协议的默认端口选择虚拟主机。
没有 SNI 时使用默认路由表。扩展 CONNECT 按普通请求的 authority 路由，也会检查 SNI 是否匹配。

## 边读请求边写响应

把签名为 `task<void>(request, body_reader&, body_writer&)` 的函数注册到同样的 `add`、`get`、`post` 或
`mount` 方法，或者直接把该函数（或路由器）交给服务器。收到请求头后即可运行处理器。适配器会让处理器及请求头一直存活到调用完成，处理器也可接收 `const request&` 或
`request&&`。请求头中的正文为空。

等待 `reader.read()` 得到一段由调用方持有的数据。空字符串表示读完，此时 `reader.trailers()` 已完整。
处理器需要缓冲整个请求时，可用 `reader.buffered_limit()` 作为上限。主动取消上传读取并等待它结束后，
可调用 `reader.abandon()` 让服务器发完响应；若仍有未读请求字节，HTTP/1 随即关闭连接。对端失败或正文超出限制时，
`read()` 以 `http::protocol_error` 失败。

在 `start()` 前调用 `co_await writer.inform(head)` 可发送 103 Early Hints 等信息性响应。
信息性响应只携带响应头，每次交换最多发送八个。
调用一次 `co_await writer.start(response_head)`，可用第二个参数给出准确的正文长度。响应头中的正文和尾字段留空。
每次都要等待 `writer.write(bytes)` 完成，并在此之前保持数据有效。处理器可以交替读写，返回即结束响应。
每个读端或写端同时只允许一个操作，且仅在处理器返回前有效。服务器无法执行的调用会从其 task 中以 `std::logic_error`
失败。[`body_reader` 与 `body_writer` 参考](README.zh.md#body_reader)列出了全部成员，包括 `accept_tunnel`、
`accept_datagrams`、`takeover` 和 `finish`。

未给出长度时，HTTP/1.1 使用分块编码，HTTP/1.0 通过关闭连接结束正文。HTTP/2 和 HTTP/3 使用 DATA 帧。设置了协议的
`max_streamed_body_bytes` 时，接收的流式正文受其约束；超出后 `read()` 以 `http::protocol_error`（`message_size`）失败。传输层对两个方向都施加背压。响应已完成而请求正文尚未读完时，HTTP/1 会在有限范围内排空输入。
在 HTTP/2 和 HTTP/3 中，处理器在发送响应头前失败时会返回 500，发送响应头后失败时只重置该流。
截止时间见 [HTTP/1 服务器选项](../http1/server.zh.md#server_options)。

## 参见

- [HTTP 消息](README.zh.md)与 [URL 客户端](clients.zh.md)
- [HTTP/1 应用](../http1/app.zh.md)：`http1::app` 在内部路由器上注册路由
- [网关服务](../gateway/README.zh.md)：`static_files` 与 `reverse_proxy` 通过 `mount` 挂载
- 教程：[HTTP 服务器](../../tutorial/03-http-server.zh.md)
