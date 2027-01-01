<!-- source-hash: 788cd50d4af9 -->
# WebSocket

[English](README.md) · [参考](../README.zh.md)

## 概述

`pace::websocket` 提供 RFC 6455 WebSocket 客户端和服务端，运行在 TCP（`ws`）之上，启用 TLS 后也可运行在已验证的
TLS（`wss`）之上：HTTP/1.1 Upgrade 握手、文本与二进制消息、分片、子协议选择、ping/pong 以及关闭握手。启用 HTTP/2
或 HTTP/3 后，同样的流也可以运行在扩展 CONNECT 流之上（[RFC 8441](https://www.rfc-editor.org/rfc/rfc8441)、
[RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)）；见 [HTTP/2](#http2) 和 [HTTP/3](#http3)。HTTP 服务器
（[`http::app`](../http/app.zh.md)、`http1::app`、`router`）的同一个路由可以用一个 [`accept_handler`](#扩展-connect)
同时提供 HTTP/1.1 Upgrade 和扩展 CONNECT。

| 头文件 | 包 config |
|:--|:--|
| `<pace/websocket.hpp>`（内容在 `<pace/websocket/stream.hpp>` 和下文的头文件中） | `websocket`（默认开启）；`secure_stream` 还需要 `tls = true`；面向 HTTP/2、HTTP/3 连接的 `connect` 重载需要 `http2 = true` 或 `http3 = true` |

本模块定义 `PACE_HAS_WEBSOCKET`。`<pace/websocket.hpp>` 包含构建所支持的部分：每个构建都包含 HTTP 路由的服务端接口
（`<pace/websocket/tunneled.hpp>`：`tunneled_stream` 和 `accept_handler`），并为每个已构建的 HTTP 版本包含对应的
`connect()` 重载（`<pace/websocket/http2.hpp>`、`<pace/websocket/http3.hpp>`），因此没有 HTTP/2 的 HTTP/3 构建也拥有
完整的 HTTP/3 WebSocket 接口。普通 `ws` 不依赖 OpenSSL，也不使用 HTTP/1 模块：WebSocket 流自行解析 Upgrade 请求
或响应；`accept_handler` 使用各 HTTP 服务器共用的 HTTP 类型（`pace.http`）。nonce 和掩码密钥来自操作系统的密码学安全随机数生成器。对应的 C++ 命名模块是 `pace.websocket`。

Upgrade 完成后，在所属 context 上构造 `websocket::message_stream adapter(std::move(ws))`，即可让
`pace::relay` 通过 ws 或 wss 转发。两端须事先约定消息格式。空**文本**消息表示单向 EOF，其余文本与二进制
消息的载荷依次组成一个字节流，可跨分片读取。空二进制消息不产生字节。写入会按帧上限拆成二进制消息。
调用 `shutdown_write()` 后仍可读取对方的回复。双方均发出 EOF 后，适配器发送正常的 WebSocket Close。
对端直接发送标准 Close 会结束整个连接。

## 概要

```cpp
#include <pace/runtime.hpp>
#include <pace/websocket.hpp>

#include <iostream>

namespace ws = pace::websocket;

pace::task<void> echo(pace::tcp::stream transport)
{
    auto socket = co_await ws::accept(
        std::move(transport),
        {"echo"},
        [](const ws::upgrade_request& request) { return request.target == "/echo"; } // Your Origin/auth policy.
    );
    while (auto message = co_await socket.receive()) // nullopt once the peer has closed.
    {
        co_await socket.send(std::move(*message));
    }
}

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void> { co_await echo(co_await listener.accept()); }
                    );

                    auto socket = co_await ws::connect(listener.local_endpoint(), "localhost", "/echo", {"echo"});
                    co_await socket.send_text("Hello from PACE");
                    if (auto reply = co_await socket.receive())
                    {
                        std::cout << std::get<std::string>(reply->payload) << " (" << socket.selected_protocol()
                                  << ")\n";
                    }
                    co_await socket.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}
```

## 类型

### `role`、`message_type` 与 `message`

```cpp
enum class role { client, server };
enum class message_type { text, binary };

struct message
{
    std::variant<std::string, std::vector<std::byte>> payload{};

    [[nodiscard]] message_type type() const noexcept;
};
```

`role` 决定流执行 Upgrade 握手的哪一方。`message` 是由分片重组而成的一条完整应用消息。它的 `payload`
对文本消息保存 `std::string`（必须是有效的 UTF-8），对二进制消息保存 `std::vector<std::byte>`（可以包含任意字节）。
`type()` 根据载荷得出 `message_type::text` 或 `message_type::binary`；默认构造的消息是空文本消息。可以用
`message{std::string("hi")}` 或 `message{bytes}` 构造消息，用 `std::get_if<std::string>(&value.payload)` 读取。

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_frame_bytes = std::size_t{64} * 1024;
    std::size_t max_message_bytes = std::size_t{1024} * 1024;
    std::size_t max_fragments = 1024;
    std::size_t max_control_frames = 1024;
};
```

每个流的上限，传给构造函数或辅助函数。

- `max_header_bytes`：HTTP Upgrade 请求头或响应头。头部解析另外最多接受 100 个字段。
- `max_frame_bytes`：单个数据帧的载荷，收发都适用。
- `max_message_bytes`：一条重组后消息的载荷。
- `max_fragments`：一条消息中的数据帧数。
- `max_control_frames`：一次 `receive()` 调用处理的 ping、pong 和 close 帧数，用于限制控制帧洪泛。

`max_header_bytes` 必须在 64 字节到 1 MiB 之间；其他各项必须大于零，且 `max_frame_bytes` 不得超过
`max_message_bytes`。在分配载荷之前就会检查大小。

### `upgrade_request`

```cpp
struct upgrade_request
{
    std::string target;
    std::string host;
    std::string origin;
    std::vector<std::string> protocols;
};
```

客户端请求的内容，由服务端的 `accept()` 返回并传给其授权回调：请求 target（路径与查询串）、`Host` 和 `Origin`
的值，以及按客户端顺序列出的所提供子协议。不暴露其他请求头。没有 `Host`、带两行 `Host` 或 `Host` 不是
`uri-host[:port]` 的请求得到 400，与 HTTP/1 服务器相同。

### `protocol_error`

```cpp
class protocol_error : public std::system_error
{
public:
    protocol_error(std::uint16_t code, const std::string& message);
    [[nodiscard]] std::uint16_t close_code() const noexcept;
};
```

WebSocket 协议违规，来自对端或 Upgrade 交换。`close_code()` 是描述它的 RFC 6455 状态码：1002（协议错误）、
1007（无效 UTF-8）、1008（策略：控制帧洪泛，或应用拒绝了 Upgrade）或 1009（消息、帧或分片超限）。它的 `code()`
在关闭码为 1009 时与 `std::errc::message_size` 比较相等，否则与 `std::errc::protocol_error` 比较相等。由于它是
`std::system_error`，应先于 `std::system_error` 捕获。

### `basic_stream`、`stream` 与 `secure_stream`

```cpp
template <class Transport>
class basic_stream
{
public:
    explicit basic_stream(Transport transport, role mode, limits bounds = {});
    ~basic_stream();
    basic_stream(basic_stream&&) noexcept;
    basic_stream& operator=(basic_stream&&) noexcept;

    // Not on tunneled_stream:
    task<void> handshake(std::string host, std::string target = "/", std::vector<std::string> protocols = {});
    task<upgrade_request> accept(std::vector<std::string> supported_protocols = {},
                                 std::function<bool(const upgrade_request&)> authorize = {});

    task<std::optional<message>> receive();
    task<std::size_t> receive_batch(std::span<message> destination);
    task<result<std::size_t>> receive_batch(as_result_t, std::span<message> destination);
    task<void> send(message value, std::size_t fragment_bytes = 0);
    task<void> send_batch(std::span<const message> messages, std::size_t fragment_bytes = 0);
    task<void> send_text(std::string text, std::size_t fragment_bytes = 0);
    task<void> send_binary(std::span<const std::byte> bytes, std::size_t fragment_bytes = 0);
    task<void> ping(std::span<const std::byte> payload = {});
    task<void> pong(std::span<const std::byte> payload = {});
    task<void> send_close(std::uint16_t code = 1000, std::string reason = {});
    task<bool> close_gracefully(std::uint16_t code = 1000, std::string reason = {},
                                std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    void close() noexcept;

    bool is_open() const noexcept;
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    std::optional<std::uint16_t> peer_close_code() const;
    std::string peer_close_reason() const;
};

using stream = basic_stream<tcp::stream>;
using secure_stream = basic_stream<tls::stream>; // with tls = true
```

运行在自有传输层之上的 WebSocket：传输层是已连接的 `tcp::stream`、已完成握手且未协商 ALPN 或协商为
`http/1.1` 的 `tls::stream`，或代理流；也可以运行在扩展 CONNECT 流之上
（[`tunneled_stream`](#tunneled_streamtunnel_transport-与-tunneled_handler)），它没有 `handshake()` 和 `accept()`，
因为 HTTP 交换本身就是它的开启握手。在从传输层读取任何 HTTP 字节之前
就把它交给 WebSocket：流自行解析 Upgrade，包括与头部一起到达的帧字节。不支持从 HTTP 服务端已解析的请求转换。

**在 HTTP 服务器上提供 WebSocket。** 由 HTTP/1、HTTP/2 或 HTTP/3 服务器提供的 [`http::app`](../http/app.zh.md)、
`http1::app` 或 `router` 的路由不使用 `basic_stream::accept`：路由运行时服务器已经读走了请求。请改为注册
[`accept_handler`](#扩展-connect)：注册在 `GET` 路由上用于 HTTP/1.1 Upgrade（`ws://`，TLS 监听器上为 `wss://`），
注册在 `CONNECT` 路由上用于扩展 CONNECT；同一个处理器可同时服务两者，会话拿到的是 `tunneled_stream`。不使用 HTTP
服务器时，仍可像[概要](#概要)那样单独准备一个监听器并用 `websocket::accept` 接受连接。

- `basic_stream(transport, mode, bounds)` 接管 `transport` 并校验 `bounds`。
- `handshake(host, target, protocols)` 执行客户端 Upgrade。`host` 是 `Host` 的值，与传输层连接的数字地址无关；
  `target` 是以 `/` 开头、不含 fragment 的 origin 形式路径与查询串；`protocols` 是提供的子协议。客户端检查精确的
  accept 密钥、`Connection` 和 `Upgrade` 记号、所选子协议确实被提供过，并且没有协商任何扩展。
- `accept(supported_protocols, authorize)` 执行服务端 Upgrade 并返回 `upgrade_request`。服务端在自己的
  `supported_protocols` 中选出第一个客户端也提供的子协议；没有交集时不选择任何子协议，这是 RFC 6455 允许的，
  如果应用必须使用某个子协议，请检查 `selected_protocol()`。`authorize` 若已设置，会同步执行且不得阻塞；返回
  false 时回应 403。无效请求回应 400，13 以外的 WebSocket 版本回应 426 并附上支持的版本。
- `receive()` 返回下一条完整消息。它重组分片，在重组后校验 UTF-8，回应 ping 并消耗 pong，在一条消息的分片之间
  也是如此。对端关闭后，它发送关闭回复、关闭传输层并返回空 optional。
- `send(value, fragment_bytes)` 以 `fragment_bytes` 大小的帧发送一条消息；0 或大于 `max_frame_bytes` 的值表示
  `max_frame_bytes`。文本会检查 UTF-8。数据在挂起期间由操作持有。`send_text` 和 `send_binary` 是简写；
  `send_binary` 在返回前复制 `bytes`。
- `ping(payload)` 和 `pong(payload)` 发送最多 125 字节的控制帧，并在返回前复制 `payload`。收到的 ping 由
  `receive()` 回应；没有 pong 回调或心跳定时器。
- `send_close(code, reason)` 发起关闭握手；之后调用 `receive()` 处理对端的回复。reason 必须是有效 UTF-8，最多
  123 字节。之后不能再发送数据。
- `close_gracefully(code, reason, linger)` 发送 close（若尚未发送），丢弃收到的消息直到对端的 close 帧到达，并在
  任何情况下都关闭传输层。对端 close 帧到达时返回 true，`linger` 先到期时返回 false（为零时不等待）；其他错误会传播，
  `linger` 为负数时在发送任何内容之前抛出 `std::invalid_argument`。逗留时间是协作式的，交换一结束就释放其定时器。
- `close()` 和析构函数立即关闭传输层，不进行关闭握手。
- `selected_protocol()` 是协商出的子协议或空字符串。`peer_close_code()` 和 `peer_close_reason()` 报告对端的 close
  帧；没有收到 close 帧或其中不含状态码时，状态码为空。

### 批量收发消息

`receive_batch(slots)` 按 `receive()` 的规则等待第一条完整消息。随后只取已在缓冲区里的完整、未分片数据帧。
遇到控制帧、分片或不完整的帧就返回，留到下一次接收时处理。返回值是从第一个槽位起写入的消息数，零表示对端
已关闭。传入空的接收区会抛出 `std::invalid_argument`，流仍可使用。
成功时只覆盖返回的槽位，其他槽位保持不变。反复传入同一组槽位可复用消息的存储。
收发繁忙的流会在帧之间定期让同一上下文中的其他任务运行。即使缓冲区中还有完整消息，当前批次也可能提前返回。再次接收即可继续。

`receive_batch(pace::as_result, slots)` 返回 `pace::result<std::size_t>`，缓冲和生命周期规则相同。
成功且值为零表示已收到对端的关闭帧。在此之前读到 EOF 属于协议错误。传输失败、协议错误和操作取消
都返回错误码，失败后应丢弃槽位内容。空接收区返回 `std::errc::invalid_argument`，重叠读取仍会抛出
`std::logic_error`。

`send_batch(messages, fragment_bytes)` 在第一次写入前检查所有消息。每条消息沿用 `send()` 的大小限制和
分片规则，客户端为每一帧生成独立掩码。相邻的小消息可以合并写入，合并时使用的临时空间不超过当前资源配置的
初始读取窗口。写入失败时，对端可能已经收到了部分数据。

两项操作都借用调用方的存储，直到对应的等待结束。接收期间不要访问目标槽位，发送期间保持消息不变。接收失败
时丢弃本批次的内容。下面的回显循环会复用同一组槽位。

```cpp
std::array<pace::websocket::message, 16> slots;
while (const auto count = co_await socket.receive_batch(slots))
{
    co_await socket.send_batch(std::span(slots).first(count));
}
```

### `tunneled_stream`、`tunnel_transport` 与 `tunneled_handler`

```cpp
class tunnel_transport; // opaque

using tunneled_stream = basic_stream<tunnel_transport>;
using tunneled_handler = std::function<task<void>(tunneled_stream&)>;
```

`tunneled_stream` 是由 HTTP 层完成开启握手的 WebSocket：一个 HTTP/2 或 HTTP/3 扩展 CONNECT 流，或者 HTTP 服务器
为 `accept_handler` 以 101 响应切换的 HTTP/1.1 连接。三个版本使用同一个类型，只要构建了 `websocket` 模块就可用。
它的 `tunnel_transport` 是不透明的：只有 [`accept_handler`](#扩展-connect) 和面向 HTTP 连接的
[`connect`](#扩展-connect) 重载能创建它。该流具备 `basic_stream` 除 `handshake()` 和
`accept()` 以外的所有成员，对它调用这两个成员无法通过编译。`tunneled_handler` 运行一个 WebSocket 会话；其中的流
在返回的 task 完成前有效。

## 函数

```cpp
template <class Transport>
task<basic_stream<Transport>> upgrade(Transport transport, std::string authority, std::string target = "/",
                                      std::vector<std::string> protocols = {}, limits bounds = {});
```

客户端：包装已连接的 TCP 或已握手的 TLS `transport`，并执行 `handshake()`。`authority` 是 `Host` 的值，需要时
包含端口，不是 URL。TLS 握手之后用这个形式建立 `wss`。

```cpp
template <class Transport>
task<basic_stream<Transport>> accept(Transport transport, std::vector<std::string> protocols = {},
                                     std::function<bool(const upgrade_request&)> authorize = {},
                                     limits bounds = {});
```

服务端：包装已接受的 TCP 或已握手的 TLS `transport`，并执行 `basic_stream::accept()`。`authorize` 为空时接受所有
请求。它只返回流；如果还需要 `upgrade_request`，请使用成员函数 `accept()`。

```cpp
task<stream> connect(io_context& io, tcp::endpoint peer, std::string authority, std::string target = "/",
                     std::vector<std::string> protocols = {}, limits bounds = {});
task<stream> connect(tcp::endpoint peer, std::string authority, std::string target = "/",
                     std::vector<std::string> protocols = {}, limits bounds = {});
```

客户端：以 TCP 连接到数字地址 `peer`，然后执行 `upgrade()`。第二种形式使用当前 context。

```cpp
task<basic_stream<proxy::stream>> connect(tcp::endpoint peer, std::string authority, proxy::connect_options options,
                                          std::string target = "/", std::vector<std::string> protocols = {},
                                          limits bounds = {});
```

需要 `proxy = true`。客户端：经 `options` 中的代理链连接到 `peer`，然后执行 `upgrade()`；见[代理连接](#代理连接)。

这些辅助函数持有自己的传输层和全部参数；`authorize` 回调按引用捕获的内容仍是借用的。它们不解析 `ws://` URL，
也不解析主机名；需要时请使用 [DNS](../dns/README.zh.md)。

### 扩展 CONNECT

```cpp
http::handler accept_handler(tunneled_handler handle, std::vector<std::string> protocols = {},
                             std::function<bool(const upgrade_request&)> authorize = {}, limits bounds = {});

task<void> connect(http2::connection& connection, std::string target, tunneled_handler handle,
                   std::vector<std::string> protocols = {}, limits bounds = {}); // with http2 = true
task<void> connect(http3::connection& connection, std::string target, tunneled_handler handle,
                   std::vector<std::string> protocols = {}, limits bounds = {}); // with http3 = true
```

`accept_handler` 返回一个用于 WebSocket 路由的 [`http::handler`](../http/README.zh.md#handler)。用
`router::add("CONNECT", path, …)` 注册时服务 HTTP/2 和 HTTP/3 上的扩展 CONNECT，注册在 `GET` 上时服务 RFC 6455
HTTP/1.1 Upgrade；同一个处理器可以同时用于两个路由：

- **扩展 CONNECT**（`:protocol` 为 `websocket` 的 `CONNECT`）：应答 200；不是有效 WebSocket 扩展 CONNECT 的请求
  应答 400。
- **HTTP/1.1 Upgrade**（`GET`）：按 `basic_stream::accept` 的规则校验请求：HTTP/1.1、没有请求体、`Upgrade` 记号中
  有 `websocket` 且 `Connection` 记号中有 `upgrade`、恰好一个格式正确的 16 字节 `Sec-WebSocket-Key`、至多一个
  `Origin`。通过服务器对连接的接管（`body_writer::accept_tunnel`）应答带 `Sec-WebSocket-Accept` 的 101，然后在切换后的
  连接上运行 `handle`，会话结束时连接关闭。关闭握手之后，服务器发送 FIN，并像 `tcp::stream::close_gracefully` 那样
  最多等待 100 毫秒客户端的 FIN，因此保持连接不关的客户端无法占住它。版本不是 13 时应答 426，附带
  `Sec-WebSocket-Version: 13`、`Upgrade: websocket` 和 `Connection: upgrade, close`；其他无效请求应答 400；在无法通过
  `GET` 升级的 HTTP/2 和 HTTP/3 上应答 400。被拒绝的 Upgrade 请求以 `Connection: close` 应答，与其他请求了路由不执行的
  Upgrade 的 HTTP/1.1 请求相同。

两种情况下，它都在 `protocols` 中选出第一个客户端也提供的子协议，询问 `authorize`（若已设置；同步执行且不得阻塞；
它能看到 target、`Host` 或 `:authority`、`Origin` 以及提供的子协议），返回 false 时应答 403，把 `bounds` 应用到流上，
然后运行 `handle`。`handle` 为空或子协议列表无效时抛出 `std::invalid_argument`。

服务器不会让空闲会话超时：握手之后，HTTP 服务器的请求超时和请求头超时不再适用。流的操作遵循处理器自己的取消和
截止时间，请在那里加以限制，例如 `with_deadline(deadline::after(60s), socket.receive())`。

`connect` 在已建立的连接上为 origin 形式的 `target` 打开扩展 CONNECT 流，提供 `protocols`，校验应答，并以该流运行
`handle`。其间连接上可以运行其他请求。`handle` 结束且会话终止后它才返回；流位于连接的请求流中，因此不能比这次调用
活得更久。target 或子协议列表无效时抛出 `std::invalid_argument`，应答被拒绝或无效时抛出 `websocket::protocol_error`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 无效的 role 或 limits，无效的 host、target 或子协议列表，Upgrade 请求超过 `max_header_bytes`，无效的发出消息（UTF-8、大小、分片数），控制帧载荷超过 125 字节，无效的关闭码或 reason | `std::invalid_argument` |
| 对端协议违规、无效或被拒绝的 Upgrade 或扩展 CONNECT、未收到 close 帧就遇到输入结束 | `websocket::protocol_error`（关闭码 1009 时错误码为 `message_size`，否则为 `protocol_error`） |
| 操作冲突、从其他 context 调用、Upgrade 之前的操作、角色不符或重复握手、关闭后发送、使用已被移出的流、TLS 传输层的 ALPN 不是 `http/1.1` | `std::logic_error` |
| 取消，或 context 已停止 | `std::system_error`，`std::errc::operation_canceled` |
| 传输层已关闭 | `std::system_error`，`std::errc::bad_file_descriptor` |
| 套接字和 TLS 错误 | 传输层抛出的 `std::system_error` |

由于 `websocket::protocol_error` 派生自 `std::system_error`，应先于 `std::system_error` 捕获它。

流会拒绝错误的掩码方向、保留位和保留操作码、扩展、非最短长度编码、意外的续帧、分片或超长的控制帧、无效 UTF-8、
无效关闭码以及超限消息。会话打开期间发生协议错误时，它会（尽力）发送相应的 close 帧并关闭传输层。活动操作中的
失败通常会关闭传输层。拒绝冲突操作或空的批量接收区时，流和已在运行的操作不受影响。

## 线程与并发

- 支持同时进行一个读和一个写，包括批量操作、升级连接和扩展 CONNECT 隧道。等待接收时可以主动推送消息，
  也可以调用 `ping()`、`pong()` 或 `send_close()`。重复读或重复写会抛出 `std::logic_error`。
  TLS 或代理传输层报告 `supports_concurrent_io() == false` 时，只允许一个操作。握手和
  `close_gracefully()` 要求两个方向都空闲。
- 自动 Pong 和 Close 会等当前帧或已合并的一次有限写入完成，再优先发送。对端关闭时，尚有分片或消息未发完的
  发送操作会报告 `std::errc::broken_pipe`。调用 `send_close()` 后，已挂起或后续发起的接收会处理关闭应答。
  对端在 Close 前发送的数据仍按原顺序交付，读到 Close 时返回空值或批量计数 0。
- 取消任一方向的活动操作都会关闭传输层，包括等待首字节的情况。移动或销毁流前须等待两个操作结束。
  多个发送者应在应用层串行写入。
- 所有成员都在传输层所属的 context 上运行。`close()` 也要在该线程上调用，或在 context 未运行时调用。

## 生命周期与所有权

- 流拥有其传输层，并在销毁时关闭它。在所有操作完成前，保持流及其 context 存活。
- 只在流空闲时移动它。被移出的流只支持析构、赋值、`close()` 和 `is_open()`。
- 单条发送持有发出的数据。批量收发借用调用方的存储。收到的消息归调用方所有。
- `authorize` 回调在 `accept()` 期间被保存，或由 `accept_handler` 返回的处理器保存；它按引用捕获的内容必须比它活得更久。
- `tunneled_stream&` 只在其 `tunneled_handler` 运行期间有效。在 HTTP/1.1 连接上，会话拥有该连接：处理器返回时连接
  关闭，服务器不再从中读取下一个请求。

## 限制与默认值

| 设置 | 默认值 | 范围 |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB | 64 字节 – 1 MiB |
| `max_frame_bytes` | 64 KiB | 非零，≤ `max_message_bytes` |
| `max_message_bytes` | 1 MiB | 非零 |
| `max_fragments` | 每消息 1024 | 非零 |
| `max_control_frames` | 每次 `receive()` 1024 | 非零 |
| Upgrade 头部字段 | 100 | 固定 |
| 控制帧载荷 | 125 字节 | 固定 |
| 关闭 reason | 123 字节 UTF-8 | 固定 |
| `close_gracefully()` 逗留时间 | 100 毫秒 | |
| 默认关闭码 | 1000 | |
| 接收缓冲区 | 每流 8 KiB | 增长到可容纳一个完整数据帧，最大 68 KiB；连续 16 个数据帧都能放入 8 KiB 后恢复为 8 KiB |

当前不支持 `permessage-deflate` 压缩、URL 解析、自动重连和部分消息的流式交付。

## 参见

- `secure_stream` 见 [TLS](../tls/README.zh.md)
- [TCP](../net/tcp.zh.md)、[HTTP/1](../http1/README.zh.md)、[HTTP/2](../http2/README.zh.md)、[HTTP/3](../http3/README.zh.md)
- `accept_handler` 见 [HTTP 处理器与路由](../http/router.zh.md)
- 教程：[WebSocket](../../tutorial/11-websocket.zh.md)
- [可运行示例](../../../examples/tutorial_websocket.cpp)
- [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455)、[RFC 8441](https://www.rfc-editor.org/rfc/rfc8441)、
  [RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)

## 代理连接

调用 `websocket::connect(peer, authority, {.proxy = chain})` 即可经代理链建立 WebSocket 连接。开启握手携带源站的
authority。可在嵌套的 `client` 选项中设置超时、截止时间或取消令牌，同时覆盖建隧道与 HTTP Upgrade 握手。
[代理选项](../proxy/README.zh.md)

## HTTP/2

同时启用包配置 `websocket = true` 和 `http2 = true`，即可使用 RFC 8441 扩展 CONNECT。
服务端把 `websocket::accept_handler(handle, protocols, authorize, bounds)` 注册到路由器的
CONNECT 路径。客户端建立 [HTTP/2 连接](../http2/README.zh.md)，调用
`co_await websocket::connect(connection, target, handle, protocols, bounds)`。

```cpp
pace::http::router routes;
const auto chat = pace::websocket::accept_handler(
    [](pace::websocket::tunneled_stream& socket) -> pace::task<void>
    {
        while (auto message = co_await socket.receive())
        {
            co_await socket.send(std::move(*message));
        }
    }
);
routes.add("CONNECT", "/chat", chat); // RFC 8441 and RFC 9220 clients
routes.get("/chat", chat);            // ws:// and wss:// clients (HTTP/1.1 Upgrade)

// Client, on an established pace::http2::connection named connection:
co_await pace::websocket::connect(
    connection,
    "/chat",
    [](pace::websocket::tunneled_stream& socket) -> pace::task<void>
    {
        co_await socket.send_text("hello");
        auto reply = co_await socket.receive();
        co_await socket.close_gracefully();
    }
);
```

客户端和服务端回调都接收一个已建立的 `websocket::tunneled_stream&`。回调期间可以收发消息，
也可以完成 WebSocket 关闭握手。其他 HTTP/2 请求可同时使用同一连接。HTTP/2 流控限制传输中尚未消费的数据量。
可通过 `http2::limits::max_streamed_body_bytes` 限制隧道接收的总字节数，默认不设总上限。
完成 WebSocket 关闭握手后通过 END_STREAM 结束 HTTP/2 流。关闭超时或直接中断时，
使用 `RST_STREAM(CANCEL)` 重置并释放隧道，无需等待对端继续发送数据。

## HTTP/3

同时启用 `websocket = true` 和 `http3 = true` 即可使用 RFC 9220，不需要 HTTP/2。把同一个
`websocket::accept_handler()` 注册到 HTTP/3 服务器的 CONNECT 路由上。在客户端建立协商了 `h3` 的 QUIC
连接，用它构造 `http3::connection`，再等待 `websocket::connect(connection, target, handle, …)`。流类型、回调、
子协议列表和授权回调都与 HTTP/2 相同。每个 WebSocket 占用一个请求流，同一连接仍可处理其他请求。
正常完成 WebSocket 关闭握手会发送流 FIN。服务端异常关闭会以 `H3_REQUEST_CANCELLED` 重置该流。
[HTTP/3 连接](../http3/README.zh.md#connection-与-request_stream)
