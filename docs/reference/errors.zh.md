<!-- source-hash: 5b534ec3af1d -->
# 错误

[English](errors.md) · [参考](README.zh.md)

## 概述

PACE 默认用异常报告失败。等待一个任务时，会重新抛出该任务抛出的异常，因此错误像普通 C++ 异常一样沿 `co_await`
链传递。各模块页面列出各自操作的错误；本页说明它们共同使用的几类错误。

| 头文件 | 包 config |
|:--|:--|
| 标准库 `<system_error>`、`<stdexcept>`；模块特有的类型见 `<pace/http.hpp>`、`<pace/websocket.hpp>`、`<pace/tls.hpp>`、`<pace/dns.hpp>` | — |

## 类型

失败由谁造成，决定了它如何报告。由对端或网络造成的失败是 `std::system_error`；调用程序自身的错误是
`std::logic_error` 或它的某个标准子类。

| 异常 | 含义 | 常见原因 |
|:--|:--|:--|
| `std::system_error` | 操作在运行时失败，原因在于网络、对端或运行环境 | 操作系统报告的套接字错误（`connection_reset`、`broken_pipe` 等）；取消；截止时间到期；格式错误的消息、违反协议或对端超出限制；TLS 握手或证书验证失败；DNS 查询失败 |
| `pace::http::protocol_error`、`pace::websocket::protocol_error`、`pace::tls::ech_retry_error` 等 | 对端违反了协议或拒绝了所提供的内容；派生自 `std::system_error`，因此像它一样被捕获和映射。错误码为 `protocol_error`，对端超出限制时为 `message_size` | 任一 HTTP 版本上格式错误、被截断、被重置或超出限制的 HTTP 消息（其子类 `http::request_refused` 表示请求可以重放）；非法的 WebSocket 帧（`close_code()` 返回发给对端的关闭码，1009 对应 `message_size`）；TLS 服务端拒绝 ECH 并发送经过认证的重试配置（`ech_retry_error`，错误码为 `protocol_error`；`retry_configs()` 返回这些配置，`tls::connect` 会用它们重试一次） |
| `std::invalid_argument` | 参数格式不正确 | 无法解析的地址、端点或 URL；非法的头部名称或值；超出范围的限制值或选项；调用方构造的头部超出 HTTP/2 或 HTTP/3 的限制；`response::headers` 中的 Content-Type（它属于 `content_type`，服务端会回答 500）；交给 HTTP 连接、却协商出其他 ALPN 协议的 TLS 流 |
| `std::out_of_range` | 下标越界 | `index >= size()` 时调用 `runtime::context(index)` |
| `std::length_error` | 调用方传入的大小超过文档规定的上限（从不用于对端发来的大小） | `size` 超过 `maximum` 的 `read_exact(size, maximum)` 或 `tcp::exchange`；超过 65536 的 UDP 接收容量；超过算法上限的加密输入 |
| `std::logic_error` | 对象当前的状态不允许这次调用，或调用顺序不对 | 从上下文以外的线程发起操作；在只允许一个操作的地方发起第二个并发操作；握手之前就使用流；在正在运行的上下文中调用阻塞式客户端；嵌套调用 `pace::run` |
| `std::overflow_error` | 一个不得回绕的计数器已经耗尽 | HPKE 上下文的序列号；内部的 64 位标识（实际上不会发生） |
| `std::bad_alloc` | 内存分配失败 | 任何会分配内存的操作都可能抛出 |

`std::logic_error` 这一族说明程序本身有错：应当修正调用，而不是重试。PACE 从不用它们报告对端发来的任何内容。
来自对端的输入，无论错在哪里，都报告为 `std::system_error`，其错误码与 `std::errc::protocol_error` 相等，或与
更具体的 `std::errc` 值相等，例如对端超出大小限制时的 `message_size`。对于对端输入，PACE 不会抛出
`std::length_error`、`std::runtime_error` 或文档未列出的类型。`std::system_error` 和协议错误描述的是网络和对端的
情况，在正确的程序里也会出现。协议错误也是 `std::system_error`，所以捕获其中某一种的 handler 要写在
`catch (const std::system_error&)` 之前，否则会被后者接走。

## 以结果值返回错误

TCP 的 `connect`（成员函数和自由函数）、`accept`、`read_some`、`write_all`，以及 UDP 的 `send_to`、
`receive_from`（含 `packet_info` 重载）均可传入首个参数 `pace::as_result`，返回 `task<pace::result<T>>`。
原生套接字调用失败、就绪等待被取消时，错误码直接写入结果。两种接口遵循相同的套接字所有权、缓冲区生命周期和并发约束。

```cpp
auto incoming = co_await listener.accept(pace::as_result);
if (!incoming) {
    log_error(incoming.error());
    co_return;
}
auto stream = std::move(incoming).value();
auto read = co_await stream.read_some(pace::as_result, buffer);
if (!read) {
    log_error(read.error());
} else if (read.value() == 0) {
    // 缓冲区非空时表示 EOF。
}
```

先检查结果再调用 `value()`，在失败结果上调用它会抛出 `std::system_error`。成功时 `error()` 为空，
包括 TCP EOF 和 UDP 空数据报。失败的 `write_all` 可能已经发送了一部分数据。在已关闭的套接字上执行操作会得到
`bad_file_descriptor`，等待中关闭则得到 `operation_canceled`，截止时间到期得到 `timed_out`。
同方向重复发起 TCP 读、写、接受，或 UDP 发送、接收，会得到 `operation_in_progress`。

已有任务（包括 TLS、QUIC 操作）可通过 `co_await pace::as_result(task)` 适配，底层任务的运行时失败会转换为结果。
`task<result<T>>` 保留 `std::system_error` 的错误码和类别，PACE 报告的所有对端错误和协议错误都属于这种情况。
无效参数映射为 `invalid_argument`，任务体内的内存分配失败映射为 `not_enough_memory`；对于来自 PACE 之外代码的异常，
`std::length_error` 映射为 `message_size`，其他 `std::runtime_error` 映射为 `io_error`。其余 `std::logic_error`（对象当前状态不允许的调用）以及上述类型之外的异常，都会在
`co_await` 处重新抛出：误用不会被报告成网络故障。求值参数及创建任务时遵循 C++ 常规的分配和异常规则。

## 错误码

`std::system_error` 携带一个 `std::error_code`。应与 `std::errc` 的值比较，而不要去匹配错误消息：

| 错误码 | 何时出现 |
|:--|:--|
| `std::errc::operation_canceled` | 操作挂起期间，上下文被停止、取消令牌被触发，或套接字被关闭 |
| `std::errc::timed_out` | 截止时间到期：`blocking_options` 的截止时间、作用域的截止时间、HTTP 截止时间，或整个 DNS 查询的时限 |
| `std::errc::bad_file_descriptor` | 套接字或流已经关闭 |
| `std::errc::protocol_error` | 对端违反了协议：格式错误或被截断的输入、非法的帧或记录、TLS 握手、证书验证或记录层失败；消息中写明原因 |
| `std::errc::not_supported`、`operation_not_supported`、`address_family_not_supported` | 平台或当前构建不具备该功能，例如操作系统不提供的选项 |
| `std::errc::message_size` | 对端的消息超出了配置的限制，或数据报放不下 |
| `std::errc::no_buffer_space` | 操作系统无法将数据报排队 |
| 其他任何值 | 直接来自操作系统（`std::system_category()` 或 `std::generic_category()`） |

DNS 失败是 `pace::dns::error_category()` 中的错误码，由 `enum class pace::dns::errc` 命名（`no_data`、`not_found`、
`server_failure`、`refused`、`bad_response` 等），因此可用 `error.code() == pace::dns::errc::not_found` 判断 NXDOMAIN；
DNS 查询被取消或整个查询超时，则改用通用的 `operation_canceled` 和 `timed_out`。SOCKS5 应答通过
`make_error_code(proxy::reply)` 映射为通用错误码（`denied` 为 `permission_denied`，`command_unsupported` 为
`operation_not_supported` 等），`proxy::reply` 也可直接转换为 `std::error_code`。更细的按模块划分的类别（例如 TLS 警报）可能在某个 1.x 版本中加入；它们的错误码
仍然与上面的通用值相等。

```cpp
try
{
    co_await stream.read_some(buffer);
}
catch (const std::system_error& error)
{
    if (error.code() == std::errc::operation_canceled)
    {
        co_return; // 正在关闭：属于预期情况
    }
    throw;
}
```

## 线程与并发

根任务或投递的函数中抛出、且未在其中捕获的异常会停止它所在的 `io_context`；`run()` 在上下文排空之后重新抛出
第一个这样的异常。`runtime` 中某个工作线程失败时，会停止其余工作线程，并在全部 join 之后重新抛出。上下文正在
停止时，根任务中未捕获的 `operation_canceled` 不视为失败。

## 参见

- [运行时](runtime/README.zh.md)：错误和取消如何在任务与上下文之间传播
- [结构化并发](runtime/structured-concurrency.zh.md)：取消令牌与截止时间
- [执行模型](../explanation/execution-model.zh.md#跨线程的错误)
