<!-- source-hash: 8db77a9220cc -->
# 网络（`pace/net.hpp`）

[English](README.md) · [参考手册](../README.zh.md)

## 概述

net 模块在 PACE 反应器之上提供非阻塞的 TCP 与 UDP 套接字、TCP、TLS 与 QUIC 流共同满足的 `pace::byte_stream`
概念、适用于任何字节流的通用辅助函数，以及文本与字节之间的零拷贝视图。

| 头文件 | 包 config |
|:--|:--|
| `<pace/net.hpp>` | 始终包含 |

`<pace/net.hpp>` 包含本模块的全部头文件：

| 头文件 | 内容 | 页面 |
|:--|:--|:--|
| `<pace/net/address.hpp>` | `pace::net` 的 IP 地址、前缀、主机与端口 | 本页 |
| `<pace/net/local.hpp>` | `pace::local` 的本地字节流和对端身份 | 本页 |
| `<pace/net/ip.hpp>` | `pace::address_family` | 本页 |
| `<pace/net/buffer.hpp>` | `pace::as_bytes`、`pace::as_writable_bytes`、`pace::as_string_view` | 本页 |
| `<pace/net/stream_io.hpp>` | `pace::byte_stream`；面向字节流的 `pace::write`、`pace::read_exact` | 本页 |
| `<pace/net/any_stream.hpp>` | `pace::any_stream`，可持有任意字节流的拥有型流 | [传输层](transports.zh.md) |
| `<pace/net/datagram_transport.hpp>` | `pace::datagram_transport`、`datagram_receipt`、`received_datagram`、`any_datagram_transport` | [传输层](transports.zh.md) |
| `<pace/net/socket_options.hpp>` | `pace::socket_options`，TCP 与 UDP 共用的原生选项 | 本页 |
| `<pace/net/client_options.hpp>` | `pace::client_options`、`pace::tcp::connect_options` | 本页 |
| `<pace/net/relay.hpp>` | `pace::relay`、`relay_options`、`relay_buffer_options`、`relay_result`、`relay_direction`、`relay_observer` | 本页 |
| `<pace/net/tcp.hpp>` | `pace::tcp`：`endpoint`、`stream`、`listener`、`listen_options`、`proxy_protocol_options`、`connect`、`listen`、`exchange` | [TCP](tcp.zh.md) |
| `<pace/net/udp.hpp>` | `pace::udp`：`endpoint`、`socket`、`bind_options`、`packet_info`、`datagram`、`packet`、`outgoing_datagram`、`incoming_datagram`、`open`、`bind`、`exchange`、`send` | [UDP](udp.zh.md) |
| `<pace/net/proxy_protocol.hpp>` | `pace::proxy_protocol`：`header`、`tlv`、`parsed_header`、`version`、`parse`、`encode`、`forward` | [TCP](tcp.zh.md#proxy-协议) |

接受 `proxy::connect_options` 的代理版 `tcp::connect` 与 `tls::connect` 重载由
[`<pace/proxy.hpp>`](../proxy/README.zh.md) 声明，`<pace/net.hpp>` 不包含它们。命名模块把它们与同名的其他重载一起导出：
在构建了代理模块时使用 `import pace.net;`（以及 `pace.tls`），并用 `import pace.proxy;` 取得 `proxy::chain`。

`pace_net` 依赖 `pace_runtime`，除 C++ 标准库和操作系统的套接字 API 之外没有其他依赖。启用 `modules = true` 时，
`import pace.net;` 导出这些页面中的名字；`io_context`、`task`、`run` 还需要 `import pace.runtime;`，或者直接用
`import pace;` 导入全部。

本模块所有页面共同遵守的规则：

- 地址是数字形式的 IPv4 或 IPv6 字符串。本模块不解析主机名，请先使用 [DNS 模块](../dns/README.zh.md)。
- 每个套接字属于一个 `io_context`：构造时传入的那个（不带 `io_context&` 参数的重载则使用当前正在运行的那个）。
  它的异步操作在该上下文的线程上执行。
- 操作返回惰性的 [`task`](../runtime/task.zh.md)：只有被 `co_await` 或 `spawn` 之后才会执行。
- 套接字只能移动、不能复制，且只能在没有未完成操作时移动。
- 流和套接字以 `std::byte` 读写：`read_some(std::span<std::byte>)` 与 `write_all(std::span<const std::byte>)`，
  UDP 数据报也使用同样的 span 类型。文本通过 [`<pace/net/buffer.hpp>`](#as_bytesas_writable_bytes-与-as_string_view)
  的视图跨过这道边界，不产生拷贝：`write_all(pace::as_bytes("text"))`、`read_some(pace::as_writable_bytes(buffer))`。
- TCP 和 UDP 热路径接受 `pace::as_result` 并以错误码报告失败。默认重载抛出异常。见[错误处理](../errors.zh.md#以结果值返回错误)。

## 客户端选项

```cpp
// <pace/net/client_options.hpp>
namespace pace
{
namespace tcp
{
struct connect_options
{
    socket_options socket{};
    std::function<void(native_socket_type)> pre_connect{};
};
}

struct client_options
{
    io_context* context = nullptr;
    std::optional<std::size_t> max_reply_size{};
    const tls::config* tls = nullptr;
    tcp::connect_options transport{};
};
}
```

TCP、UDP、TLS 客户端辅助函数（`tcp::connect`、`tcp::exchange`、`udp::exchange`、`udp::send`、`tls::connect`、
`tls::exchange`）接受 `pace::client_options`。两个结构体都可以复制，因此同一个具名选项对象可用于多次调用。

- `context`：协程在开始执行时读取运行中的 context，显式的 `context` 必须与之相同（否则抛出 `std::logic_error`）。
  阻塞入口拥有新建的 context，传入非空 `context` 会抛出 `std::invalid_argument`。
- `max_reply_size` 限制交换应答的分配。TCP/TLS 默认 1 MiB，UDP 默认 65536 字节。
- `tls` 指向借用的 TLS 配置，必须比调用活得更久；为空时使用经过验证的系统信任。
- `transport` 为 TCP 与 TLS 提供原生套接字设置和 `pre_connect` 钩子。钩子在选定地址族之后、原生 connect 之前，
  以借用的原生句柄同步运行；抛出异常会中止这次尝试。复制选项时也会复制其中的可调用对象。

时间预算不属于 `client_options`。协程形式继承它所在的操作边界，因此期限和取消由调用方提供：

```cpp
auto reply = co_await pace::with_deadline(
    pace::deadline::after(2s),
    pace::udp::async_exchange(peer, pace::as_bytes("query"), {.max_reply_size = 512})
);
```

阻塞形式（`tcp::exchange`、`udp::exchange`、`udp::send`、`tls::exchange`）在 `client_options` 之前接受
[`blocking_options`](../runtime/run.zh.md#blocking_options)：默认总预算 30 秒，另有取消令牌和绝对期限，例如
`pace::tcp::exchange(peer, request, 4, {.timeout = 5s})`。超时报告 `std::errc::timed_out`；在运行 PACE 上下文的
线程上调用阻塞形式会抛出 `std::logic_error`。

## 套接字选项

```cpp
// <pace/net/socket_options.hpp>
namespace pace
{
struct socket_options
{
    std::optional<unsigned> interface_index{};
    std::optional<std::uint32_t> mark{};
    std::optional<unsigned> routing_table{};
    std::optional<bool> dont_fragment{};
    bool transparent = false;
    std::optional<bool> keepalive{};
    std::optional<std::chrono::seconds> keepalive_idle{};
    std::optional<std::chrono::seconds> keepalive_interval{};
    std::optional<int> keepalive_count{};
    std::optional<std::chrono::milliseconds> user_timeout{};
    bool fast_open = false;
};
}
```

用于 TCP 监听器（`listen_options::socket`）、出站 TCP 与 TLS 连接（`connect_options::socket`）以及 UDP 套接字
（`udp::bind_options::socket`）的原生选项。未设置的字段保留操作系统默认值。

| 字段 | 原生选项 | 适用于 |
|:--|:--|:--|
| `interface_index` | 绑定网络接口（`IP_BOUND_IF`、`SO_BINDTODEVICE`、`IP_UNICAST_IF` 等）；零表示清除绑定 | TCP、UDP |
| `mark` | Linux `SO_MARK`、FreeBSD `SO_USER_COOKIE` | TCP、UDP |
| `routing_table` | FreeBSD `SO_SETFIB` | TCP、UDP |
| `dont_fragment` | DF / 路径 MTU 发现；未设置时保留内核策略 | TCP、UDP |
| `transparent` | Linux 非本地绑定的 `IP_TRANSPARENT` / `IPV6_TRANSPARENT`；UDP 套接字还会收到原始目的地址 | TCP、UDP |
| `keepalive` | `SO_KEEPALIVE` | TCP |
| `keepalive_idle` | 第一次探测前的空闲时间（`TCP_KEEPIDLE`，Apple 上为 `TCP_KEEPALIVE`） | TCP |
| `keepalive_interval` | 两次探测的间隔（`TCP_KEEPINTVL`） | TCP |
| `keepalive_count` | 断开连接前允许无应答的探测次数（`TCP_KEEPCNT`） | TCP |
| `user_timeout` | Linux `TCP_USER_TIMEOUT` | TCP |
| `fast_open` | 用于可重放数据的 TCP Fast Open；`tcp::exchange` 在握手中发送请求 | TCP |

时长或 `keepalive_count` 不为正时抛出 `std::invalid_argument`；在 UDP 套接字上设置仅适用于 TCP 的字段同样如此。
平台不支持的选项抛出 `std::system_error`，错误码为 `std::errc::operation_not_supported`；内核和权限错误原样传出。

## 概要

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <iostream>
#include <string_view>

pace::task<void> demo(pace::io_context& io)
{
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
    auto server = co_await listener.accept();

    co_await pace::write(client, "ping"); // 拥有自己的字符串
    const auto request = co_await pace::read_exact(server, 4); // 自有的字节
    std::cout << pace::as_string_view(request) << '\n';

    co_await server.write_all(pace::as_bytes("pong")); // 借用这些字节
    std::array<char, 64> buffer{};
    const auto count = co_await client.read_some(pace::as_writable_bytes(buffer));
    std::cout << std::string_view(buffer.data(), count) << '\n';
}

int main()
{
    pace::run(demo);
}
```

## 类型

### `address_family`

```cpp
// <pace/net/ip.hpp>
namespace pace
{
enum class address_family
{
    unspecified,
    ipv4,
    ipv6
};
}
```

TCP、UDP 端点或套接字的地址族。

| 取值 | 作为输入（端点、套接字构造函数） | 作为输出（查询端点） |
|:--|:--|:--|
| `unspecified` | 由数字地址推断地址族；套接字在首次使用时确定 | 从不返回 |
| `ipv4` | 地址必须是 IPv4 | IPv4 套接字地址 |
| `ipv6` | 地址必须是 IPv6（`::ffff:127.0.0.1` 这类 IPv4 映射地址算作 IPv6） | IPv6 套接字地址 |

显式指定的地址族与地址不符时抛出 `std::invalid_argument`。`local_endpoint()`、`remote_endpoint()` 和收到的数据报
发送方总是报告原生套接字地址的具体地址族。

### 双栈 UDP 的接口绑定

`ipv6_only = false` 时，`interface_index` 同时约束 IPv6 与映射的 IPv4，显式传零会清除两者的绑定。
提供 `SO_BINDTODEVICE` 的系统只绑定一次设备。按协议族设置的平台先绑定 IPv6，再设置 IPv4。
Windows 的 IPv4 索引按网络字节序传递。编译时缺少所需选项会报 `operation_not_supported`，
内核拒绝时保留原生错误。第二步失败时关闭套接字，包括清零失败。未设置索引时保持系统默认行为。

### 地址、主机与前缀

以下类型仅依赖 net。解析无效文本返回 `std::nullopt`，不执行 DNS 查询。
`ip_address` 接受无方括号和区域后缀的数字地址，`bytes()` 借用该对象内的网络字节序数据。
IPv4 映射地址保留 IPv6 身份，调用 `unmapped()` 可显式转换。
`ip_address::from_bytes()` 复制 `std::uint8_t` 或 `std::byte` 的网络字节序数据。4 字节生成 IPv4，
16 字节生成 IPv6，其他长度返回 `std::nullopt`。调用后可立即复用输入缓冲区。
`ip_prefix` 保留主机位，`contains()` 按同族二进制地址比较。CONNECT-IP 仍拒绝带非零主机位的网络前缀。
`host_port` 接受 ASCII 主机名、IPv4 或带方括号的 IPv6 和十进制端口，默认允许 1 到 65535。
监听时可显式允许端口零。IPv6 主机字段不含方括号，`to_string()` 会补回方括号。

```cpp
auto endpoint = pace::net::host_port::parse("[::1]:0", pace::net::port_policy::allow_zero);
auto prefix = pace::net::ip_prefix::parse("192.0.2.37/24").value();
auto peer = pace::net::ip_address::parse("::ffff:192.0.2.1").value();
auto copy = pace::net::ip_address::from_bytes(peer.bytes()).value();
bool matches = prefix.contains(copy.unmapped());
auto network = prefix.network().to_string(); // "192.0.2.0"
```

### 本地字节流

`local::supported()` 报告文件系统 Unix 域套接字支持。使用仅由受信任进程写入的目录和未占用的绝对路径。
`listen` 不覆盖已有条目。关闭或析构时仅在路径仍指向同一设备和 inode 的套接字时尝试清理。
检查和删除是两个系统调用，目录权限由应用管理。进程异常退出后可能需要手动清理遗留文件。

```cpp
auto server = pace::local::listen("/run/myservice/control.sock");
auto client = co_await server.accept();
pace::local::credentials identity = client.peer_credentials();
```

客户端用 `co_await pace::local::connect(path)` 连接。监听器允许一个在途 `accept()`，关闭会取消等候，
已接入的流可继续使用。`local::stream` 满足 `byte_stream`，可配合 `with_deadline` 和 `with_cancellation`。
等待取消完成后再销毁对象。`peer_credentials_supported()` 报告系统是否提供连接建立时的 UID 和 GID，
Linux 使用 `SO_PEERCRED`，macOS 和 FreeBSD 使用 `getpeereid`。查询失败抛出 `std::system_error`。
需要身份的服务应在授权前拒绝无法验证的连接。Windows 上两项能力均为假，调用会报 `operation_not_supported`。
应用自行处理授权、消息边界和更新协议。

### `byte_stream`

```cpp
// <pace/net/stream_io.hpp>
namespace pace
{
template <class Stream>
concept byte_stream =
    requires(Stream& stream, const Stream& owner, std::span<std::byte> input, std::span<const std::byte> output) {
        { stream.read_some(input) } -> std::same_as<task<std::size_t>>;
        { stream.write_all(output) } -> std::same_as<task<void>>;
        { stream.shutdown_write() } -> std::same_as<task<void>>;
        { stream.close() } noexcept;
        { owner.context() } noexcept -> std::same_as<io_context&>;
    };
}
```

属于某个 `io_context` 的已连接、有序、双向字节流。[`tcp::stream`](tcp.zh.md#stream)、
[`tls::stream`](../tls/README.zh.md#stream) 和 [`quic::stream`](../quic/README.zh.md#stream) 都满足它，应用自己的
类型也可以满足。[`pace::write`](#write)、[`pace::read_exact`](#read_exact) 以及
[`tls::stream` 的通用构造函数](../tls/README.zh.md#自定义传输层)接受任何 `byte_stream`，
[`pace::any_stream`](transports.zh.md#any_stream) 则以同一个类型持有其中任意一种。`udp::socket` 不是字节流：它传输的
是数据报，而不是流；它是一个 [`datagram_transport`](transports.zh.md#datagram_receipt-与-datagram_transport)。

概念只检查签名。满足它的类型还要遵守以下契约：

| 成员 | 契约 |
|:--|:--|
| `read_some(buffer)` | 以 1 到 `buffer.size()` 个字节完成；只有在流结束时（以及缓冲区为空时）才以 0 完成 |
| `write_all(bytes)` | 在传输层接收了全部字节后完成，而不是在对端收到之后 |
| `shutdown_write()` | 结束本方向：对端读到流结束，本端仍然可以读 |
| `close()` | 将流标记为关闭，取消挂起的操作。完成式后端在处理完最后一条完成通知后释放底层句柄。 |
| `context()` | 执行该流全部操作的 `io_context` |

同一时间可以有一个读和一个写未完成，除非该类型规定了更严格的限制：`tls::stream` 总共只允许一个操作。缓冲区在操作
完成前一直被借用。

| 类型 | `shutdown_write()` | `close()` |
|:--|:--|:--|
| `tcp::stream` | 发送 FIN | 关闭套接字 |
| `tls::stream` | 发送 `close_notify`；读取持续到对端的 `close_notify` | 关闭传输层，不发送 `close_notify` |
| `quic::stream` | 排队 FIN，与 `finish_write()` 相同 | 重置两个方向，与 `reset()` 相同 |

应用类型只要转发给自己拥有的流即可满足该概念，例如统计收到的字节数：

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <cstddef>
#include <span>
#include <utility>

class counting_stream
{
public:
    explicit counting_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        const auto count = co_await inner_.read_some(buffer);
        received_ += count;
        co_return count;
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner_.write_all(bytes);
    }

    pace::task<void> shutdown_write()
    {
        return inner_.shutdown_write();
    }

    void close() noexcept
    {
        inner_.close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::tcp::stream inner_;
    std::size_t received_ = 0;
};

static_assert(pace::byte_stream<counting_stream>);
```

## 函数

### `as_bytes`、`as_writable_bytes` 与 `as_string_view`

```cpp
// <pace/net/buffer.hpp>
namespace pace
{
[[nodiscard]] std::span<const std::byte> as_bytes(std::string_view text) noexcept;
[[nodiscard]] std::span<std::byte> as_writable_bytes(std::span<char> characters) noexcept;
[[nodiscard]] std::span<std::byte> as_writable_bytes(std::string& text) noexcept;
[[nodiscard]] std::string_view as_string_view(std::span<const std::byte> bytes) noexcept;
}
```

文本与流读写的字节之间的视图。它们都不拷贝也不分配内存：结果指向实参的存储，只在该存储有效期间有效。

| 函数 | 结果 |
|:--|:--|
| `as_bytes(text)` | 把 `text` 的字符看作字节，供 `write_all` 和 `send_to` 使用；接受字符串字面量、`std::string` 或 `std::string_view` |
| `as_writable_bytes(characters)` | 把字符缓冲区（`std::array<char, N>`、`std::vector<char>`、`char` 数组）看作可写字节，供 `read_some` 和 `receive_from` 使用 |
| `as_writable_bytes(text)` | 把已设好大小的 `std::string` 的字符看作可写字节，用于读入其中；字符串大小不变 |
| `as_string_view(bytes)` | 把字节看作 `std::string_view`，用于解析或打印读到的内容；接受 span、`std::vector<std::byte>` 或 `std::array<std::byte, N>` |

```cpp
co_await stream.write_all(pace::as_bytes("GET / HTTP/1.0\r\n\r\n"));

std::string reply(512, '\0');
reply.resize(co_await stream.read_some(pace::as_writable_bytes(reply)));
```

传给 `as_bytes` 的临时 `std::string` 一直存活到完整表达式结束，因此
`co_await stream.write_all(pace::as_bytes(prefix + body))` 是安全的；但保存在变量里的视图不能比它的字符串活得久。
与 `std::as_bytes` 不同，`pace::as_bytes` 接受的是文本而不是 span。已经存放 `std::byte` 的缓冲区（例如
`std::array<std::byte, N>` 或 `std::vector<std::byte>`）直接传入即可。

PACE 用 `std::byte` 承载二进制数据：调用读取的字节用 span（`std::span<const std::byte>`），调用返回的字节用
`std::vector<std::byte>`。`std::string` 和 `std::string_view` 只用于文本。这些辅助函数就是两者之间的桥梁，因此通过
字节接口传递文本的代码不需要 `reinterpret_cast`。

### `write`

```cpp
template <byte_stream Stream>
task<void> write(Stream& stream, std::string text);
template <byte_stream Stream>
task<void> write(Stream& stream, std::vector<std::byte> bytes);
```

用 `stream.write_all` 写出 `text` 的全部字符或 `bytes` 的全部字节。任务拥有它的参数，因此传入临时对象、或在任务
执行前就离开作用域的值都是安全的：左值参数会被复制，右值会被移动。文本用 `std::string` 形式，二进制数据（例如
`read_exact` 或 `proxy_protocol::encode` 的结果）用 `std::vector<std::byte>` 形式。完成只表示字节已交给传输层，
不表示对端已收到或处理。`write_all` 抛出的异常原样传播。

### `read_exact`

```cpp
template <byte_stream Stream>
task<void> read_exact(Stream& stream, std::span<std::byte> bytes);
template <byte_stream Stream>
task<std::vector<std::byte>> read_exact(
    Stream& stream,
    std::size_t size,
    std::size_t maximum = std::size_t{1024} * 1024
);
```

反复调用 `read_some`，直到读满所请求的字节数。它从不越过请求的长度读取，因此下一条消息的字节仍留在流中。请求长度
为零时不读取，直接完成。

- span 重载填充调用方的缓冲区，该缓冲区在任务完成前必须保持有效。操作失败时，缓冲区的某个前缀可能已被改写。字符
  缓冲区请以 `pace::as_writable_bytes(buffer)` 传入。
- `size` 重载以自有的 `std::vector<std::byte>` 返回恰好 `size` 个字节；文本用 `pace::as_string_view(result)`
  读取。当 `size > maximum` 时，它在分配内存和读取之前抛出
  `std::length_error`。`maximum` 限制的是分配大小而不是流；消息更大时请调高它。

`read_exact` 不带超时，也不做任何分帧：下一条消息有多少字节由调用方决定（例如来自长度前缀）。如需限制等待时间，
请使用[截止时间](../runtime/structured-concurrency.zh.md)。

## 错误

| 情形 | 异常 |
|:--|:--|
| 读满之前遇到 EOF（`read_exact`） | `std::system_error`，错误码 `std::errc::connection_reset` |
| `size > maximum`（`read_exact`） | `std::length_error`，发生在任何 I/O 之前 |
| 传输错误、取消、流已关闭 | 由 `read_some` / `write_all` 原样传播 |

`as_bytes`、`as_writable_bytes` 和 `as_string_view` 都是 `noexcept`，不会失败。

## 线程与并发

这些辅助函数在流所属的上下文上执行，并沿用该流的并发规则。`read_exact` 在整个执行期间算作一个读操作：完成之前不要
在同一个流上启动其他读操作。在 `tls::stream` 上则不要启动任何其他操作，因为 TLS 同一时间只允许一个操作。`write`
算作一个写操作。`<pace/net/buffer.hpp>` 的视图不做 I/O，可以在任何线程上使用。

## 生命周期与所有权

流是借用的：任务完成之前，流必须存活、地址不变，并留在其所属上下文上。`write` 拥有它的字节；`read_exact` 的
span 重载借用调用方的缓冲区。`<pace/net/buffer.hpp>` 的视图借用它们所指向的存储：在所有使用该视图的操作完成之前，
该存储必须存活且不被修改。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| `read_exact` 的 `maximum` 默认值 | 1 MiB（`1024 * 1024` 字节） |

## 参见

- [TCP](tcp.zh.md)、[UDP](udp.zh.md)
- [TLS](../tls/README.zh.md)、[DNS](../dns/README.zh.md)、[QUIC](../quic/README.zh.md)
- [任务](../runtime/task.zh.md)、[运行程序](../runtime/run.zh.md)、[结构化并发](../runtime/structured-concurrency.zh.md)
- 教程：[TCP](../../tutorial/05-tcp.zh.md)、[UDP](../../tutorial/06-udp.zh.md)
- 指南：[协议调优](../../guides/protocol-tuning.zh.md)
- [迁移到字节接口](../../migration/0.6-to-1.0.zh.md#字节流只有一套字节接口)

## 双向转发

```cpp
// <pace/net/relay.hpp>
namespace pace
{
struct relay_buffer_options
{
    std::size_t initial = 16 * 1024;
    std::size_t maximum = 16 * 1024;
};

struct relay_options
{
    std::optional<std::chrono::milliseconds> idle_timeout{};
    std::optional<std::chrono::milliseconds> linger{};
    bool splice = false;
    relay_buffer_options a_to_b{}, b_to_a{};
    bool splice_after_growth = false;
};

enum class relay_direction
{
    a_to_b,
    b_to_a
};

template <class Observer>
concept relay_observer = requires(Observer& observer, relay_direction direction, std::size_t bytes) {
    { observer.before_write(direction, bytes) } -> std::same_as<task<void>>;
};

struct relay_result
{
    std::uint64_t a_to_b = 0;
    std::uint64_t b_to_a = 0;
};

template <byte_stream A, byte_stream B, class Observer = /* none */>
task<relay_result> relay(A& a, B& b, relay_options options = {}, Observer observer = {});
}
```

`co_await pace::relay(a, b, options)` 在两个流共同的 context 上双向转发。TCP 流、QUIC 双向流和已完成握手的 TLS 流可以任意配对。转发期间，relay 独占 TLS 会话。自定义传输须允许一次读和一次写同时进行。收到 EOF 时，relay 向另一端发送 TCP FIN、QUIC FIN 或 TLS `close_notify`，对端仍可回传数据。两个方向均结束后返回字节数 `a_to_b` 和 `b_to_a`。运行中出错、取消或超时会关闭两端。流属于其他 context 时抛出 `std::logic_error`；同一个流传入两次时抛出 `std::invalid_argument`。

每个方向的复制缓冲独立配置。默认使用固定的 16 KiB 池。初始值必须大于零且不超过上限，上限必须能用 `ptrdiff_t` 表示，参数无效时在开始读写前抛出 `std::invalid_argument`。一次满读写完后，下次读容量翻倍，最多增长至上限。短读立即写入，不等待填满。最多保留每个 context 原有的 16 个 16 KiB 池槽，超过 16 KiB 的缓冲在该方向结束时释放。默认情况下，`splice = true` 会立即尝试管道转发，回退到复制时应用配置的缓冲大小。

同时开启 `splice` 和 `splice_after_growth` 可以先用小缓冲复制。每个方向独立扩容，等下次读容量达到各自的上限并转发完预读数据，再尝试切换到管道。初始值和上限相等时可以立即尝试。扩容期间按需分配，进入管道转发前释放复制缓冲。短消息不需要等更多数据到达。

下面为从源站到客户端的写入预留 7 字节帧头，反向使用默认值。实际帧头由应用处理。

```cpp
pace::relay_options options;
options.b_to_a = {16 * 1024 - 7, 64 * 1024 - 7};
auto totals = co_await pace::relay(client, origin, options);
```

`relay_options::idle_timeout` 限制无进展时间，`linger` 限制第一次 EOF 后等待反向结束的时间。默认不设置，表示不限制；设置的时长必须为正（否则抛出 `std::invalid_argument`）。到期时以 `std::errc::timed_out` 结束转发。默认没有观察者。第四个参数可以是满足 `relay_observer` 的观察者，其 `before_write(direction, size)` 返回 `task<void>`，可在写入前限速。在 Linux 上，两个普通 TCP 流可用 `.splice = true` 请求经管道转发。网关的明文 HTTP/1 升级隧道从每方向 2,032 字节扩容到 16 KiB 后再尝试管道转发。SOCKS5 默认立即尝试。涉及 TLS、带帧的流或观察者时走复制路径。遇到 TCP 紧急数据标记时，该方向切换为复制。
