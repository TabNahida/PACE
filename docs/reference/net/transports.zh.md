<!-- source-hash: 0675f2bad975 -->
# 类型擦除的传输层（`any_stream`、`any_datagram_transport`）

[English](transports.md) · [网络](README.zh.md)

## 概述

`pace::any_stream` 持有任意 [`byte_stream`](README.zh.md#byte_stream)，`pace::any_datagram_transport<Peer>` 持有任意
`datagram_transport<Peer>`，各自是一个拥有所有权、只能移动的对象。借助它们，API 可以接受应用提供的“一条流”或“一条
数据报路径”而不必成为模板：来自另一层的流（SOCKS 或 HTTP CONNECT 隧道、TLS 流、用户态 TCP 协议栈或其他代理协议给出的
流），或者一条数据报路径，例如绑定到某个出口网卡的套接字、另一个代理的 UDP 关联。

| 头文件 | 内容 | 包 config |
|:--|:--|:--|
| `<pace/net/any_stream.hpp>` | `pace::any_stream` | 始终包含 |
| `<pace/net/datagram_transport.hpp>` | `pace::datagram_transport`、`pace::datagram_receipt`、`pace::received_datagram`、`pace::any_datagram_transport` | 始终包含 |

两个头文件都由 `<pace/net.hpp>` 包含；在 `modules = true` 时，这些名字由 `import pace.net;` 导出。

谁接受它们：

- `any_stream` 本身满足 `byte_stream`，所以凡是接受字节流的地方都接受它：`pace::write`、`pace::read_exact`、
  `pace::relay`，以及把任意流变成 TLS 流的 [`tls::stream` 通用构造函数](../tls/README.zh.md#自定义传输层)。
- [`http1::basic_connection<any_stream>`](../http1/client.zh.md#basic_connection-connection-secure_connection) 在任意流上
  运行 HTTP/1 客户端交换：`http` 直接走这条流，`https` 走建立在它之上的 `tls::stream`。
- `any_datagram_transport<Peer>` 用 `Peer` 表示对端：数值 UDP 对端用 `udp::endpoint`（`udp::socket` 本身就是
  `datagram_transport<udp::socket, udp::endpoint>`）；对端可能是主机名时用协议自己的地址类型，例如 SOCKS5 目标地址
  （`proxy::address`）。
- [代理客户端](../proxy/README.zh.md#基于调用方的传输层)在 `any_stream` 上运行 SOCKS5 握手（`proxy::open`）和 HTTP
  CONNECT（`proxy::http_connect`），在 `any_datagram_transport<proxy::address>` 上运行 SOCKS5 UDP 关联；关联本身也是这样的
  传输层，因此关联可以嵌套。

## 概要

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <cstddef>
#include <iostream>
#include <span>
#include <string_view>
#include <utility>

// Takes any stream without being a template.
pace::task<void> greet(pace::any_stream stream)
{
    co_await pace::write(stream, "hello");
    co_await stream.shutdown_write();
}

// Takes any datagram path whose peers are UDP endpoints.
pace::task<void> ping(pace::any_datagram_transport<pace::udp::endpoint>& path, pace::udp::endpoint peer)
{
    co_await path.send_to(pace::as_bytes("ping"), peer);
}

pace::task<void> demo(pace::io_context& io)
{
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
    auto server = co_await listener.accept();
    co_await greet(std::move(client)); // a tcp::stream converts to any_stream
    std::array<char, 16> text{};
    const auto size = co_await server.read_some(pace::as_writable_bytes(text));
    std::cout << std::string_view(text.data(), size) << '\n';

    auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
    pace::any_datagram_transport path = pace::udp::bind(io, {"127.0.0.1", 0}); // any_datagram_transport<udp::endpoint>
    co_await ping(path, receiver.local_endpoint());
    std::array<std::byte, 16> buffer{};
    const auto datagram = co_await receiver.receive_from(buffer);
    std::cout << pace::as_string_view(std::span(buffer).first(datagram.size)) << '\n';
}

int main()
{
    pace::run(demo);
}
```

## 类型

### `any_stream`

```cpp
// <pace/net/any_stream.hpp>
namespace pace
{
class any_stream
{
public:
    template <class Stream>
    requires byte_stream<Stream> && std::move_constructible<Stream> && (!std::is_reference_v<Stream>)
             && (!std::is_const_v<Stream>) && (!std::same_as<Stream, any_stream>)
    any_stream(Stream&& stream);
    any_stream(any_stream&&) noexcept;
    any_stream& operator=(any_stream&&) noexcept;
    any_stream(const any_stream&) = delete;
    any_stream& operator=(const any_stream&) = delete;
    ~any_stream();

    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] bool supports_concurrent_io() const noexcept;
    [[nodiscard]] std::string selected_protocol() const;
    [[nodiscard]] io_context& context() const noexcept;

    template <class Stream>
    [[nodiscard]] Stream* target() noexcept;
    template <class Stream>
    [[nodiscard]] const Stream* target() const noexcept;
};
}
```

一个拥有所有权的字节流，持有任意 `byte_stream`：`tcp::stream`、`tls::stream`、`quic::stream`、`proxy::stream`、
`http::tunnel` 或应用类型。构造函数是隐式的，与 `std::function` 的一样，所以接受 `any_stream` 的函数可以接受任何移入
的流。它只接受右值：具名的流必须移入，可复制的流类型也不会被意外复制。它本身是 `byte_stream`；无法再把一个 `any_stream` 包进另一个（此时用的是移动构造函数）。

| 成员 | 作用 |
|:--|:--|
| 构造函数 | 接管一条已连接的流（TLS 流需已完成握手），并在堆上分配一次 |
| `read_some`、`write_all`、`shutdown_write` | 转发给被包装的流，沿用其契约与限制 |
| `close_gracefully(linger)` | 被包装的流有 `close_gracefully(linger)` 时调用它；否则先 `shutdown_write()`（已调用过则跳过），再丢弃输入直到流结束、`linger` 到期或满 64 KiB，然后 `close()`；带 `finish_write()` 的流除外（见下文） |
| `close()` | 立即关闭被包装的流；挂起的操作以 `std::errc::operation_canceled` 结束。幂等 |
| `is_open()` | `close()`、`close_gracefully()` 或移动之后为假；被包装的流有 `is_open()` 且返回假时也为假 |
| `supports_concurrent_io()` | 被包装的流有 `supports_concurrent_io()` 时返回其结果，否则为真 |
| `selected_protocol()` | 被包装的流协商出的 ALPN 协议 ID，取自其 `selected_protocol()`（`tls::stream` 或 `proxy::stream` 有该成员），否则为空。声明该成员的应用类型同样返回 ALPN 协议 ID，例如 `http/1.1` 或 `h2` |
| `context()` | 被包装的流的上下文；被移走的 `any_stream` 仍然报告它 |
| `target<Stream>()` | 被包装的流是 `Stream` 时返回指向它的指针，否则为空 |

被包装的流保留自己的规则。它允许时，可以同时有一个读和一个写在进行：TCP、QUIC 以及基于 TCP 的 TLS 允许，
`supports_concurrent_io()` 返回假的类型不允许。`close()` 与析构的行为同被包装类型的 `close()` 与析构函数一样：
`tcp::stream` 关闭套接字，`tls::stream` 不发 `close_notify` 直接关闭其传输层，`quic::stream` 则重置。只有被包装类型
才提供的功能，例如 `tcp::stream::set_no_delay()` 或 `tls::stream::peer_certificates()`，在没有操作进行时通过
`target<Stream>()` 使用。

被包装的流没有 `close_gracefully` 时，`close_gracefully` 像 `tcp::stream` 一样对待 linger：linger 为零时关闭紧随
shutdown，到达 linger 是正常完成，负的 linger 在发送任何数据之前抛出 `std::invalid_argument`。定时器和调用方的取消都会
关闭被包装的流，所以即使流的读操作不观察取消，等待也会结束；此时报告调用方取消自身的原因（截止时间为 `timed_out`）。
错误和取消会关闭流并向外传播。

带 `finish_write()` 的被包装流（`quic::stream` 或 `webtransport::stream`）在 shutdown 之后永远不会被关闭，因为它的
`close()` 会重置流，丢弃已排队的 FIN 和对端尚未确认的数据。无论是零 linger、linger 到期、64 KiB 上限还是出错，
`close_gracefully` 都把它留给其析构函数（析构函数仍会送出已排队的数据），并报告 `is_open() == false`；它的排空通过
任务取消结束，这类流会观察取消。

可选成员会被检查：被包装的类型若以与上述不同的签名声明 `is_open`、`supports_concurrent_io`、`selected_protocol` 或
`close_gracefully`（例如没有 `noexcept` 的 `supports_concurrent_io()`），会编译失败并给出说明预期签名的消息，而不是
默默忽略该成员。建立在 `any_stream` 之上的 `tls::stream` 保持它在被包装的 `tcp::stream` 或 `proxy::stream` 之上的
行为：被取消的、正在等待输入的读操作会让 TLS 流保持可用。

在 Linux 上，`pace::relay` 配合 `relay_options::splice` 可以在两个 `any_stream` 之间使用 splice，前提是被包装的流是
`tcp::stream` 或普通的 TCP 代理隧道；建立在这样的 `any_stream` 之上的 `http::tunnel` 也可以。只有 PACE 自己的流可以
交出其套接字用于 splice：splice 会绕过它们的 `read_some` 和 `write_all`。

开销：流位于堆上，所以移动 `any_stream` 只移动一个指针，被包装的流留在原处。每个操作是一次虚函数调用，直接返回被包装的流
自己的 task：没有自己的协程帧，也没有自己的分配。在一台 Apple M 系列机器上的回环 TCP 连接中，64 字节的往返乒乓和
16 KiB 的批量写入，有无 `any_stream` 的测量结果相同（每次往返约 10.5 µs，约 8 GB/s）；对比一条操作立即完成的流，调用只多
不到一纳秒。如果改为把流移入对象内部（小缓冲区设计），每个连接可以省下那一次分配，但对象会和最大的流一样大，每次移动都要
移动流，而且仍然放不下 `tls::stream`。

被移走的 `any_stream` 报告 `is_open() == false` 和它的 `context()`；`close()` 什么也不做，调用 `read_some`、
`write_all`、`shutdown_write` 和 `close_gracefully` 时抛出 `std::logic_error`。

`http::tunnel` 同样可以持有任意字节流，可以拥有（`tunnel::own`）也可以借用（`tunnel::borrow`）；HTTP 服务器和客户端在
CONNECT、Upgrade 和接管时交出的就是它，它只转发字节流成员。若要以同一个类型存放或传递你拥有的流，请使用
`any_stream`：它转发上述可选成员，通过 `target<Stream>()` 交还被包装的流，并且是 `http1::basic_connection<any_stream>`
以及其他接受调用方流的 API 所接受的类型。隧道本身也可以移入 `any_stream`。

### `received_datagram`

```cpp
// <pace/net/datagram_transport.hpp>
namespace pace
{
template <class Peer>
struct received_datagram
{
    std::size_t size = 0;
    Peer sender{};
    bool truncated = false;
};
}
```

接收到调用方缓冲区中的一个数据报：复制的字节数（零长度数据报不表示流结束）、它来自哪个对端，以及它是否大于缓冲区
（此时其余部分已被丢弃）。对 `udp::endpoint` 而言，`udp::datagram` 有相同的成员。

### `datagram_receipt` 与 `datagram_transport`

```cpp
namespace pace
{
template <class Receipt, class Peer>
concept datagram_receipt = requires(Receipt& receipt) {
    { receipt.size } -> std::convertible_to<std::size_t>;
    { receipt.sender } -> std::convertible_to<Peer>;
    { receipt.truncated } -> std::convertible_to<bool>;
};

template <class Transport, class Peer>
concept datagram_transport = requires(Transport& transport, const Transport& owner, std::span<std::byte> input,
                                      std::span<const std::byte> output, const Peer& peer) {
    { transport.send_to(output, peer) } -> std::same_as<task<std::size_t>>;
    // transport.receive_from(input) returns task<R> for an R that satisfies datagram_receipt<R, Peer>
    { transport.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
}
```

一条在某个 `io_context` 上与以 `Peer` 命名的对端之间收发完整数据报的路径。`udp::socket` 满足
`datagram_transport<udp::socket, udp::endpoint>`，应用类型也可以满足。满足它的类型还要遵守以下契约：

| 成员 | 契约 |
|:--|:--|
| `send_to(bytes, peer)` | 发送一个数据报，在路径接受它之后以其大小完成；不保证送达 |
| `receive_from(buffer)` | 以复制到 `buffer` 中的一个数据报、它的发送方以及是否被截断完成 |
| `close()` | 立即释放路径；挂起的操作以 `std::errc::operation_canceled` 结束 |
| `context()` | 运行每个操作的 `io_context` |

除非类型声明了更严格的限制，同一时间可以有一个发送和一个接收在进行。缓冲区借用到操作完成。可选的
`bool is_open() const noexcept` 由 `any_datagram_transport::is_open()` 使用；签名不同的 `is_open` 会使
`any_datagram_transport` 编译失败。

### `any_datagram_transport`

```cpp
namespace pace
{
template <class Peer>
class any_datagram_transport
{
public:
    using peer_type = Peer;

    template <class Transport>
    requires datagram_transport<Transport, Peer> && std::move_constructible<Transport>
             && (!std::is_reference_v<Transport>) && (!std::is_const_v<Transport>)
             && (!std::same_as<Transport, any_datagram_transport>)
    any_datagram_transport(Transport&& transport);
    any_datagram_transport(any_datagram_transport&&) noexcept;
    any_datagram_transport& operator=(any_datagram_transport&&) noexcept;
    any_datagram_transport(const any_datagram_transport&) = delete;
    any_datagram_transport& operator=(const any_datagram_transport&) = delete;
    ~any_datagram_transport();

    task<std::size_t> send_to(std::span<const std::byte> bytes, Peer peer);
    task<received_datagram<Peer>> receive_from(std::span<std::byte> buffer);
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;

    template <class Transport>
    [[nodiscard]] Transport* target() noexcept;
    template <class Transport>
    [[nodiscard]] const Transport* target() const noexcept;
};

template <class Transport>
any_datagram_transport(Transport&&) -> any_datagram_transport</* the type of the receipt's sender */>;
}
```

一个拥有所有权的 `datagram_transport<Peer>`，可持有任何满足它的类型，本身也满足它。推导指引从传输层 `receive_from`
报告的内容中取得 `Peer`，所以 `any_datagram_transport path = udp_socket;` 是一个
`any_datagram_transport<udp::endpoint>`。

| 成员 | 作用 |
|:--|:--|
| 构造函数 | 接管右值 `transport`，并在堆上分配一次 |
| `send_to(bytes, peer)` | 通过被包装的传输层发送一个数据报。字节借用到完成；task 拥有 `peer` |
| `receive_from(buffer)` | 把一个数据报接收到 `buffer` |
| `close()` | 立即关闭被包装的传输层；挂起的操作以 `std::errc::operation_canceled` 结束。幂等 |
| `is_open()` | `close()` 或移动之后为假；被包装的传输层有 `is_open()` 且返回假时也为假 |
| `context()` | 被包装的传输层的上下文；被移走的对象仍然报告它 |
| `target<Transport>()` | 被包装的传输层是 `Transport` 时返回指向它的指针，否则为空 |

`send_to` 在自己的协程帧中运行并持有 `peer`，所以被包装的 `send_to` 可以按引用接收对端并挂起。被包装的接收结果类型是
`received_datagram<Peer>` 时，`receive_from` 直接转发被包装的 task；否则多用一个协程帧转换结果（`udp::socket` 就是这种
情况，它的结果是 `udp::datagram`）。被移走的对象报告 `is_open() == false` 和它的 `context()`；`close()` 什么也不做，
调用 `send_to` 和 `receive_from` 时抛出 `std::logic_error`。

## 错误

| 情况 | 异常 |
|:--|:--|
| 被包装的流或传输层的操作失败 | 原样抛出其异常 |
| 有操作挂起时调用 `close()` | 该操作抛出带 `std::errc::operation_canceled` 的 `std::system_error`（对遵守契约的类型而言） |
| 负的 linger（`any_stream::close_gracefully`） | `std::invalid_argument`，在发送任何数据之前 |
| 在被移走的对象上执行操作 | `std::logic_error` |
| 类型不满足 `byte_stream` 或 `datagram_transport<Peer>`，或者传入的是左值 | 构造函数不参与重载决议：编译期错误 |
| 可选成员以不同的签名声明 | 说明预期签名的 `static_assert` |

## 线程与生命周期

两种类型都属于所包装对象的上下文，并像被包装的对象一样在那里使用。只在没有操作进行时移动它们；被包装的对象本身从不移动。
缓冲区借用到每个操作完成。销毁包装对象即销毁被包装的对象。
