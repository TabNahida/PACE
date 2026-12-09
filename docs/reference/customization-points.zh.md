<!-- source-hash: 8bac3339c42f -->
# 定制点

[English](customization-points.md) · [参考](README.zh.md)

## 概述

定制点是由应用编写、由 PACE 调用的类型或可调用对象：TLS 运行于其上的字节流、QUIC 拥塞控制器、SOCKS5 认证方法、HTTP
处理器。本页列出所有定制点、各自必须满足的 concept 或签名，以及一个最小实现。本页的每个示例都复制自
`tests/customization/customization_tests.cpp`，该测试编译这些示例，并在运行有意义时运行它们；页面与测试不一致时，
`scripts/check_snippets.py` 会让 CI 失败。

| 定制点 | 用于 | 要求 | 头文件 |
|:--|:--|:--|:--|
| [字节流](#字节流) | `pace::write`、`pace::read_exact`、`pace::relay`、`tls::stream`、`tls::serve_ech_frontend` | concept `pace::byte_stream` | `<pace/net/stream_io.hpp>` |
| [中继观察者](#中继观察者) | `pace::relay` | concept `pace::relay_observer` | `<pace/net/relay.hpp>` |
| [数据报传输层](#数据报传输层) | `pace::any_datagram_transport` | concept `pace::datagram_transport` | `<pace/net/datagram_transport.hpp>` |
| [HTTP 处理器](#http-处理器) | `http::router`、`http::make_handler`、`http1::app`、`http::app`、所有 `serve` | 四种可调用形式 | `<pace/http/router.hpp>` |
| [TLS 回调](#tls-回调) | `tls::config`、`crypto::credentials` | `std::function` 签名 | `<pace/tls/handshake.hpp>` |
| [ECH 路由](#分离模式-ech-路由) | `tls::serve_ech_frontend` | 可调用对象 `(const tls::ech_route&)` | `<pace/tls/ech_split.hpp>` |
| [QUIC 策略集](#quic-策略集) | `quic::basic_connection`、`quic::basic_listener` | concept `quic::policy_set` | `<pace/quic/policies.hpp>` |
| [拥塞控制器](#拥塞控制器) | `policy_set::congestion_control` | concept `quic::cc::controller` | `<pace/quic/congestion.hpp>` |
| [数据报变换](#数据报变换) | `policy_set::packet_transform` | concept `quic::datagram_transform` | `<pace/quic/policies.hpp>` |
| [数据报端口](#数据报端口) | `policy_set::packet_io` | concept `quic::datagram_port` | `<pace/quic/policies.hpp>` |
| [连接 ID 生成器](#连接-id-生成器) | `policy_set::connection_id` | concept `quic::connection_id_generator` | `<pace/quic/policies.hpp>` |
| [路径策略](#路径策略) | `policy_set::path_control` | concept `quic::path_policy` | `<pace/quic/policies.hpp>` |
| [路径调度器](#路径调度器) | `policy_set::scheduler` | concept `quic::path_scheduler` | `<pace/quic/policies.hpp>` |
| [包追踪器](#包追踪器) | `policy_set::tracer` | concept `quic::packet_tracer` | `<pace/quic/policies.hpp>` |
| [SOCKS5 认证方法](#socks5-认证) | `proxy::authentication<Methods...>` | concept `proxy::authentication_method`、`proxy::command_aware_method` | `<pace/proxy/auth.hpp>` |
| [SOCKS5 认证策略](#socks5-认证) | `proxy::serve`、`proxy::open`、`proxy::chain::append`、`gateway::serve_gateway` | concept `proxy::authentication_policy` | `<pace/proxy/auth.hpp>` |
| [策略回调](#策略回调) | `proxy::server_options`、`proxy::connect_udp_options`、`proxy::password_method` | `proxy::policy_callback<R(Args...)>` | `<pace/proxy/policy_callback.hpp>` |
| [其他回调](#其他回调) | 若干模块的选项 | `std::function` 签名 | 所在模块的头文件 |

## 误用如何报告

缺少某项要求的类型会编译失败，并给出一条点名该要求的消息，而不是 PACE 模板深处的错误。有三种机制：

- **受检查的类型。** 接受 QUIC 策略集、SOCKS5 方法或策略、HTTP 处理器、中继观察者或 ECH 路由的类模板和函数，会对每项
  要求各用一个 `static_assert` 检查该类型，检查失败时不再实例化其他代码。消息点名成员及其签名：

  ```text
  error: static assertion failed: QUIC congestion_control: needs a member std::uint64_t pacing_rate() const
  (bytes per second)
  ```

- **受约束的模板。** 与其他重载同名的函数保留 `requires` 子句，以便 `requires` 表达式可以测试它们：`pace::write`、
  `pace::read_exact`、`pace::relay` 的两个流以及 `tls::stream` 的构造函数都接受 `byte_stream`。编译器报告该类型缺少的
  第一项要求，例如 ``because 'stream.shutdown_write()' would be invalid``。
- **封闭集合。** 有些类模板只为 PACE 自己的类型而存在，不是定制点：`http1::basic_connection`（基于 `tcp::stream`、
  `tls::stream`、`proxy::stream` 或可容纳其他任意字节流的 `pace::any_stream`）和 `websocket::basic_stream`（前三种
  以及 HTTP/2、HTTP/3 隧道）。使用其他传输时，`static_assert` 会说明这一点，而不是留到链接时报错。同样，加密解析器的上游 `dns::transport` 是不透明的：只有
  `dns::dns_over_tls`、`dns_over_https` 和 `dns_over_quic` 能创建它。

`tests/compile_fail/` 为每条消息准备了一个误用示例；CI 中 `scripts/check_compile_fail.py` 用 GCC 和 Clang 编译每个
示例，检查它以该消息失败、至多一个错误，并检查修正后的版本能够编译。

## 字节流

```cpp
template <class Stream>
concept byte_stream = requires(Stream& stream, const Stream& owner, std::span<std::byte> input,
                               std::span<const std::byte> output) {
    { stream.read_some(input) } -> std::same_as<task<std::size_t>>;
    { stream.write_all(output) } -> std::same_as<task<void>>;
    { stream.shutdown_write() } -> std::same_as<task<void>>;
    { stream.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
```

同一个上下文上已连接、有序、双向的字节流。`read_some` 以 1 到 `size` 个字节完成，只在流结束时返回 0；`write_all` 在
所有字节都被接受后完成；`shutdown_write` 结束本方向，同时仍可读取；`close` 立即释放流，并以
`std::errc::operation_canceled` 恢复挂起的操作。同一时间可以各有一个读和一个写在进行。TCP、TLS、QUIC 和代理流都满足它。

传输具备以下可选成员时，`tls::stream` 会使用它们：`bool is_open() const noexcept`、
`bool supports_concurrent_io() const noexcept`（返回 false 时串行化读写）以及
`task<void> close_gracefully(std::chrono::milliseconds)`（TLS 流优雅关闭时使用）。
[`pace::any_stream`](net/transports.zh.md#any_stream) 以同一个类型持有任意字节流，供接受流而不想成为模板的 API 使用；
它转发同样的可选成员，以及 `selected_protocol()`。

<!-- snippet: byte-stream -->
```cpp
// A byte stream that counts the bytes it carries; it works with pace::write, pace::read_exact, pace::relay and
// tls::stream like the built-in streams.
class counted_stream
{
public:
    explicit counted_stream(pace::tcp::stream inner)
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
        sent_ += bytes.size();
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

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::tcp::stream inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};
```

## 中继观察者

```cpp
template <class Observer>
concept relay_observer = requires(Observer& observer, relay_direction direction, std::size_t bytes) {
    { observer.before_write(direction, bytes) } -> std::same_as<task<void>>;
};
```

`pace::relay` 可选的最后一个参数，在传输期间由中继拥有。每次写入之前都会以方向和数据块大小调用 `before_write`；它可以
挂起以执行带宽预算，它抛出的异常会以该异常结束中继。

<!-- snippet: relay-observer -->
```cpp
// Lets a relay forward at most `limit` bytes in total, then fails the transfer.
struct byte_budget
{
    std::size_t limit = 0;

    pace::task<void> before_write(pace::relay_direction, std::size_t bytes)
    {
        if (bytes > limit)
        {
            throw std::system_error(std::make_error_code(std::errc::file_too_large), "relay budget exhausted");
        }
        limit -= bytes;
        co_return;
    }
};
```

## 数据报传输层

```cpp
template <class Transport, class Peer>
concept datagram_transport = requires(Transport& transport, const Transport& owner, std::span<std::byte> input,
                                      std::span<const std::byte> output, const Peer& peer) {
    { transport.send_to(output, peer) } -> std::same_as<task<std::size_t>>;
    // transport.receive_from(input) returns task<R> for an R that satisfies datagram_receipt<R, Peer>
    { transport.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
```

一条在同一个上下文上与以 `Peer` 命名的对端之间收发完整数据报的路径。`send_to` 在路径接受数据报后以其大小完成；
`receive_from` 通过带有大小、发送方和截断标志成员的类型报告结果，例如 `udp::datagram` 或 `received_datagram<Peer>`；
`close` 立即释放路径，并以 `std::errc::operation_canceled` 恢复挂起的操作。同一时间可以各有一个发送和一个接收在进行。
`udp::socket` 以 `udp::endpoint` 为对端满足它，
[`pace::any_datagram_transport<Peer>`](net/transports.zh.md#any_datagram_transport) 以同一个类型持有任意满足它的类型。

<!-- snippet: datagram-transport -->
```cpp
// A UDP path that counts the datagrams it carries; any_datagram_transport<udp::endpoint> holds it like a udp::socket.
class counted_path
{
public:
    explicit counted_path(pace::udp::socket inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, pace::udp::endpoint peer)
    {
        ++sent_;
        return inner_.send_to(bytes, std::move(peer));
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        auto datagram = co_await inner_.receive_from(buffer);
        ++received_;
        co_return datagram;
    }

    void close() noexcept
    {
        inner_.close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::udp::socket inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};
```

## HTTP 处理器

`http::handler` 由以下四种形式之一构造；`make_handler`、`router::add`、`get`、`post`、`mount` 以及各应用的 `route`
都接受其中任意一种：

| 形式 | 签名 | 运行时机 |
|:--|:--|:--|
| 缓冲 | `http::response(http::request)` 或 `http::response()` | 整个请求体到达之后 |
| 缓冲、异步 | `task<http::response>(http::request)` 或 `task<http::response>()` | 同上，以协程运行 |
| 流式 | `task<void>(http::request, http::body_reader&, http::body_writer&)` | 请求头到达后立即运行 |
| 服务 | 带有 const `http::handler as_handler()` 的类型 | 运行它返回的处理器 |

路由器本身也是处理器。请求参数可以按值或按 const 引用接受。处理器的各个副本共享同一个可调用对象，它可能在多个工作线程上
并发运行。

<!-- snippet: http-handlers -->
```cpp
// The four kinds of handler, registered on one router.
struct health_check // A service: anything with a const as_handler() returning http::handler.
{
    pace::http::handler as_handler() const
    {
        return pace::http::make_handler([] { return pace::http::text("ok\n"); });
    }
};

pace::http::router make_routes()
{
    pace::http::router routes;
    // Buffered: takes the request (or nothing) and returns a response...
    routes.get(
        "/hello",
        [](const pace::http::request& incoming) { return pace::http::text("hello " + incoming.target); }
    );
    // ...or a task<response>, to wait for something first.
    routes.get(
        "/later",
        [](pace::http::request) -> pace::task<pace::http::response>
        {
            co_await pace::sleep_for(1ms);
            co_return pace::http::text("later\n");
        }
    );
    // Streaming: runs as soon as the head arrives, reads the body in chunks and writes the response.
    routes.post(
        "/upper",
        [](pace::http::request, pace::http::body_reader& body, pace::http::body_writer& out) -> pace::task<void>
        {
            co_await out.start({.status = 200});
            for (auto chunk = co_await body.read(); !chunk.empty(); chunk = co_await body.read())
            {
                std::ranges::transform(chunk, chunk.begin(), [](unsigned char c) { return std::toupper(c); });
                co_await out.write(chunk);
            }
        }
    );
    routes.mount("/health", health_check{});
    return routes;
}
```

## TLS 回调

`tls::config` 的字段和 `crypto::credentials` 的构造参数。每个都是 `std::function`，因此任何签名兼容的可调用对象都可以；
签名不对时在赋值处转换失败。

| 字段 | 签名 | 调用时机 |
|:--|:--|:--|
| `select_identity` | `std::shared_ptr<const crypto::credentials>(std::string_view server_name, std::span<const std::byte> client_hello)` | 服务端，每次握手；返回空指针则拒绝握手 |
| `verify_peer` | `bool(const crypto::certificate_chain&)` | 代替 CA 验证；叶证书在前 |
| `select_client_identity` | `std::shared_ptr<const crypto::credentials>(const tls::client_certificate_request&)` | 客户端，服务器请求证书时 |
| `on_ticket` | `void(std::shared_ptr<const tls::session_ticket>)` | 客户端，每张恢复票据 |
| `accept_early_data` | `bool(std::span<const std::byte> ticket_digest, std::chrono::system_clock::time_point replay_until)` | 服务端，每次 0-RTT 尝试 |
| `on_client_hello` | `tls::client_hello_action(const tls::client_hello&)` | TCP 服务端，在握手写出任何字节之前 |
| `finalize_client_hello` | `void(tls::client_hello_builder&)` | TCP 客户端，每个 ClientHello |
| `finalize_server_hello` | `void(tls::server_hello_builder&)` | TCP TLS 1.3 服务端，每个 ServerHello；有意违反 RFC 8446 |
| `key_log` | `void(std::string_view)` | 每个密钥一行 NSS 密钥日志 |
| `crypto::credentials::signing_callback` | `std::vector<std::byte>(crypto::signature_scheme, std::span<const std::byte>)` | 使用外部密钥时每次签名 |

<!-- snippet: tls-callbacks -->
```cpp
// TLS callbacks: the server picks its certificate per SNI name; the client accepts exactly one leaf certificate.
pace::tls::config server_config(std::shared_ptr<const pace::crypto::credentials> localhost)
{
    pace::tls::config config;
    config.select_identity = [localhost](std::string_view server_name, std::span<const std::byte>)
    {
        return server_name == "localhost" ? localhost : nullptr; // Null rejects the handshake.
    };
    return config;
}

pace::tls::config client_config(std::vector<std::byte> expected_leaf)
{
    pace::tls::config config;
    config.verify_peer = [expected_leaf](const pace::crypto::certificate_chain& chain)
    { return !chain.empty() && chain.front() == expected_leaf; };
    return config;
}
```

## 分离模式 ECH 路由

`tls::serve_ech_frontend` 的 `route` 对每个连接调用一次，参数是 `const tls::ech_route&`（内层服务器名，以及是否接受了
ECH），返回一个 task 或其他可等待对象，产出连接到后端的字节流。

<!-- snippet: ech-route -->
```cpp
// The route of a split-mode ECH frontend: one backend per inner server name.
auto ech_route = [](const pace::tls::ech_route& route) -> pace::task<pace::tcp::stream>
{
    const std::uint16_t port = route.server_name == "private.example" ? 9443 : 8443;
    co_return co_await pace::tcp::connect({"127.0.0.1", port});
};
```

## QUIC 策略集

```cpp
template <class P>
concept policy_set = cc::controller<typename P::congestion_control>
                     && datagram_transform<typename P::packet_transform>
                     && datagram_port<typename P::packet_io>
                     && connection_id_generator<typename P::connection_id>
                     && path_policy<typename P::path_control>
                     && path_scheduler<typename P::scheduler>
                     && packet_tracer<typename P::tracer>;
```

`quic::basic_connection<P>` 和 `quic::basic_listener<P>` 接受一个策略集：一个含七个成员类型的结构体。从
`quic::default_policies` 派生，并替换你需要的成员。实例化 `default_policies` 以外策略集的翻译单元要包含
`<pace/quic/custom_policies.hpp>`。每个成员分别检查，缺少的成员类型会被点名报告。原先叫 `trace` 的成员现在是
`tracer`；qlog 用 `transport_options::qlog` 设置。

<!-- snippet: quic-policy-set -->
```cpp
// A policy set replaces the members it names and inherits the rest from default_policies.
struct custom_policies : quic::default_policies
{
    using congestion_control = fixed_window;
    using packet_transform = xor_mask;
    using packet_io = counted_socket;
    using connection_id = server_tagged_ids;
    using path_control = loopback_paths;
    using scheduler = primary_first;
    using tracer = datagram_counter;
};
```

### 拥塞控制器

```cpp
template <class Controller>
concept controller = std::default_initializable<Controller>
                     && requires(Controller c, const Controller view, const sample& event) {
                            c.on_packet_sent(event);
                            c.on_ack(event);
                            c.on_loss(event);
                            c.on_persistent_congestion(event);
                            { view.congestion_window() } -> std::convertible_to<std::uint64_t>;
                            { view.pacing_rate() } -> std::convertible_to<std::uint64_t>;
                        };
```

每条路径默认构造一个控制器；所有调用都在连接的上下文上运行。窗口以字节计，步调速率以字节每秒计。可选成员，存在时使用：
`on_ecn_ce(const cc::sample&)`（没有它时 ECN 标记按丢包处理）、`reset_path()`（没有它时，对端地址改变后用新控制器替换
旧的）以及 `std::string_view state_name(cc::clock::time_point) const`（qlog 记录的状态）。`connection.congestion(path)`
返回某条路径的控制器。

<!-- snippet: quic-congestion -->
```cpp
// A fixed window and pacing rate, for a link whose capacity is known in advance.
struct fixed_window
{
    std::uint64_t window = 64 * 1200;
    std::uint64_t rate = 12'500'000; // Bytes per second: 100 Mbit/s.

    void on_packet_sent(const quic::cc::sample&)
    {
    }

    void on_ack(const quic::cc::sample&)
    {
    }

    void on_loss(const quic::cc::sample&)
    {
    }

    void on_persistent_congestion(const quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return window;
    }

    std::uint64_t pacing_rate() const
    {
        return rate;
    }
};
```

### 数据报变换

```cpp
template <class T>
concept datagram_transform = std::copy_constructible<T> && requires(T& t, std::vector<std::byte>& datagram) {
    { t.encode(datagram) } -> std::convertible_to<bool>;
    { t.decode(datagram) } -> std::convertible_to<bool>;
};
```

就地改写每个发出（`encode`）和收到（`decode`）的 UDP 载荷；返回 false 则丢弃该数据报。每个套接字持有自己的副本。
`basic_connection` 和 `basic_listener` 的构造函数接受一个初始值。

<!-- snippet: quic-transform -->
```cpp
// Masks every datagram with one byte. Both ends must use the same transform.
struct xor_mask
{
    std::byte key{0x5a};

    bool encode(std::vector<std::byte>& datagram) const
    {
        for (auto& byte : datagram)
        {
            byte ^= key;
        }
        return true;
    }

    bool decode(std::vector<std::byte>& datagram) const
    {
        return encode(datagram);
    }
};
```

### 数据报端口

```cpp
template <class S>
concept datagram_port = std::same_as<S, io::injected>
                        || requires(S& s, io_context& io, udp::endpoint to, std::span<std::byte> in,
                                    std::span<const std::byte> out) {
                               S(io, to);
                               { s.receive_from(in) } -> std::same_as<task<udp::datagram>>;
                               { s.send_to(out, to) } -> std::same_as<task<std::size_t>>;
                               { s.local_endpoint() } -> std::convertible_to<udp::endpoint>;
                               s.close();
                           };
```

连接读写数据报所经由的对象：`io::udp_socket`（默认）、形状与 `udp::socket` 相同的类型，或 `io::injected`，即由应用
拥有的端口：应用把收到的每个数据报交给 `inject()`，PACE 通过端口的 `send` 函数发送。可选成员，存在时使用：接受
`udp::bind_options` 的构造函数（用于把路径绑定到网络接口），以及接受 `udp::packet_info` 的 `receive_from`/`send_to`
重载（ECN 与源地址）。

<!-- snippet: quic-port -->
```cpp
// A UDP socket that counts the datagrams a connection sends through it.
struct counted_socket
{
    static inline std::atomic<std::size_t> sent{0};
    pace::udp::socket socket;

    counted_socket(pace::io_context& io, pace::udp::endpoint local)
        : socket(io, std::move(local))
    {
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        return socket.receive_from(buffer);
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> data, pace::udp::endpoint peer)
    {
        ++sent;
        return socket.send_to(data, std::move(peer));
    }

    pace::udp::endpoint local_endpoint() const
    {
        return socket.local_endpoint();
    }

    void close()
    {
        socket.close();
    }
};
```

### 连接 ID 生成器

```cpp
template <class C>
concept connection_id_generator = std::copy_constructible<C> && requires(const C& c) {
    { c() } -> std::same_as<std::vector<std::byte>>;
};
```

每次调用返回一个 1 到 20 字节的新连接 ID；同一监听器的所有 ID 长度相同。`quic::cid::lb_config` 是面向负载均衡器的
QUIC-LB 生成器。

<!-- snippet: quic-connection-id -->
```cpp
// 8-byte connection IDs whose first byte names this server, for a load balancer that routes on it.
struct server_tagged_ids
{
    std::byte server{0x07};

    std::vector<std::byte> operator()() const
    {
        std::vector<std::byte> id(8);
        pace::crypto::random_bytes(std::span(id).subspan(1));
        id.front() = server;
        return id;
    }
};
```

### 路径策略

```cpp
template <class P>
concept path_policy = std::default_initializable<P>
                      && requires(P& p, const udp::endpoint& address, std::uint32_t id, unsigned count) {
                             { p.accept(address, address) } -> std::convertible_to<bool>;
                             { p.initially_backup(id, address, address) } -> std::convertible_to<bool>;
                             { p.abandon_after_pto(id, count) } -> std::convertible_to<bool>;
                         };
```

是否使用一条新路径（`accept(local, remote)`）、新的多路径路径是否以备用路径开始，以及在若干次探测超时后是否放弃一条路径。
从 `quic::path::standard` 派生，可以只替换一个钩子而保留其他钩子。

<!-- snippet: quic-path-policy -->
```cpp
// Accepts new paths only from loopback peers; keeps path::standard's other hooks.
struct loopback_paths : quic::path::standard
{
    bool accept(const pace::udp::endpoint&, const pace::udp::endpoint& remote) const
    {
        return remote.address == "127.0.0.1" || remote.address == "::1";
    }
};
```

### 路径调度器

```cpp
template <class S>
concept path_scheduler = std::default_initializable<S>
                         && requires(S& s, std::span<const sched::path_candidate> paths) {
                                { s(paths) } -> std::convertible_to<std::uint32_t>;
                            };
```

在候选路径（从不为空）中为下一个包选择路径：候选路径是已验证且有可用连接 ID 的路径，每条带有 ID、平滑 RTT、可以再次发送的
时间（为零表示现在）以及是否为备用路径。

<!-- snippet: quic-scheduler -->
```cpp
// Sends on the lowest-numbered path that is not a backup, else on the first candidate.
struct primary_first
{
    std::uint32_t operator()(std::span<const quic::sched::path_candidate> paths) const
    {
        const auto primary = std::ranges::find_if(paths, [](const auto& path) { return !path.backup; });
        return primary != paths.end() ? primary->id : paths.front().id;
    }
};
```

### 包追踪器

```cpp
template <class T>
concept packet_tracer = std::default_initializable<T> && requires(T& t, bool outgoing, std::size_t size) {
    t.packet(outgoing, size);
};
```

对每个发出（`outgoing` 为 true）或收到的数据报同步调用，参数是它的字节数。

<!-- snippet: quic-tracer -->
```cpp
// Counts the datagrams of every connection that uses it.
struct datagram_counter
{
    static inline std::atomic<std::size_t> outgoing{0}, incoming{0};

    void packet(bool sent, std::size_t)
    {
        ++(sent ? outgoing : incoming);
    }
};
```

## SOCKS5 认证

```cpp
template <class Method>
concept authentication_method = requires(const Method& method, stream& conn, role as, std::size_t maximum) {
    { Method::id } -> std::convertible_to<std::uint8_t>;
    { method.authenticate(conn, as, maximum) } -> std::same_as<task<std::string>>;
};

template <class Method>
concept command_aware_method = authentication_method<Method>
                               && requires(const Method& method, stream& conn, role as, std::size_t maximum,
                                           command cmd) {
                                      { method.authenticate(conn, as, maximum, cmd) }
                                          -> std::same_as<task<std::string>>;
                                  };

template <class Policy>
concept authentication_policy =
    requires(const Policy& policy, stream& conn, role as, handshake_options options, command cmd) {
        { policy.negotiate(conn, as, options, cmd) } -> std::same_as<task<std::string>>;
        { std::bool_constant<Policy::requires_authentication>{} };
    };
```

方法有一个单字节 `id`（0 到 254，在一个策略内互不相同），在任一 `role` 上以最多 `maximum` 字节的帧运行其子协商，返回
认证得到的身份（无则为空）。`command_aware_method` 还会收到随后的命令。`proxy::authentication<Methods...>` 把多个方法
组合成一个策略；服务端优先选择客户端也提供的第一个方法。完整的策略自行协商，并声明 `requires_authentication`，只有在它
拒绝所有未认证对端时才为 true：SOCKS5 服务器据此推导开放中继检查。

<!-- snippet: socks-method -->
```cpp
// A private SOCKS5 method (0x80): the client sends a length-prefixed token, the server answers 0 to accept it.
struct token_method
{
    static constexpr std::uint8_t id = 0x80;
    std::string token;

    pace::task<std::string> authenticate(proxy::stream& conn, proxy::role as, std::size_t maximum) const
    {
        if (as == proxy::role::client)
        {
            std::vector<std::byte> frame{static_cast<std::byte>(token.size())};
            const auto text = pace::as_bytes(token);
            frame.insert(frame.end(), text.begin(), text.end());
            co_await pace::write(conn, std::move(frame));
            const auto answer = co_await pace::read_exact(conn, 1);
            if (answer[0] != std::byte{0})
            {
                throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
            }
            co_return std::string{};
        }
        const auto size = std::to_integer<std::size_t>((co_await pace::read_exact(conn, 1))[0]);
        const auto offered = co_await pace::read_exact(conn, std::min(size, maximum));
        const bool accepted = pace::as_string_view(offered) == token;
        co_await pace::write(conn, std::vector<std::byte>{static_cast<std::byte>(accepted ? 0 : 1)});
        if (!accepted)
        {
            throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
        }
        co_return "token-user"; // The authenticated identity.
    }
};
```

<!-- snippet: socks-policy -->
```cpp
// A whole policy that counts negotiations around authentication<token_method>.
struct counted_authentication
{
    static constexpr bool requires_authentication = true; // Every peer must present the token.
    proxy::authentication<token_method> inner;
    std::shared_ptr<std::atomic<unsigned>> negotiations = std::make_shared<std::atomic<unsigned>>(0);

    pace::task<std::string> negotiate(
        proxy::stream& conn,
        proxy::role as,
        proxy::handshake_options options,
        proxy::command cmd
    ) const
    {
        ++*negotiations;
        co_return co_await inner.negotiate(conn, as, options, cmd);
    }
};
```

## 策略回调

`proxy::policy_callback<R(Args...)>` 保存任何给定 `Args...` 时返回 `R` 或 `task<R>` 的可调用对象，因此策略可以等待
数据库或限流器而不阻塞上下文。各副本共享同一个可调用对象。

| 字段 | 签名 |
|:--|:--|
| `proxy::server_options::authorize` | `access_decision(const access_request&)` |
| `proxy::server_options::authorize_endpoint` | `bool(const access_request&)` |
| `proxy::connect_udp_options::authorize` | `access_decision(const access_request&)` |
| `proxy::connect_udp_options::authorize_endpoint` | `bool(const access_request&)` |
| `proxy::connect_udp_options::authenticate` | `std::optional<std::string>(const http::request&)` |
| `proxy::password_method::verify` | `bool(const password_request&)` |

<!-- snippet: policy-callback -->
```cpp
// An authorization callback may answer at once or, as here, as a coroutine.
proxy::server_options loopback_only_options()
{
    proxy::server_options options;
    options.authorize = [](const proxy::access_request& request) -> pace::task<proxy::access_decision>
    {
        co_await pace::this_context().yield(); // A database or rate limiter could be consulted here.
        co_return proxy::access_decision{.allow = request.target.host == "127.0.0.1"};
    };
    return options;
}
```

## 其他回调

以下是签名固定的 `std::function` 字段；它们何时运行见各自的页面。

| 字段 | 签名 |
|:--|:--|
| `client_options::pre_connect` | `void(native_socket_type)` |
| `http1::server_options::admit` | `http1::admission(const http1::request_head&)` |
| `http::request_stream::upload`、`receive`、`trailers` | `task<std::string>()`、`task<void>(const http::response&, http::body_reader&)`、`http::header_map()` |
| `websocket::stream::accept(protocols, authorize)` | `bool(const websocket::upgrade_request&)` |
| `proxy::server_options::before_write` | `task<void>(const access_request&, relay_direction, std::size_t)` |
| `proxy::server_options::report` | `void(const access_request&, relay_result, std::error_code)` |
| `proxy::server_options::handoff` | `task<void>(tcp::stream, std::vector<std::byte>)` |
