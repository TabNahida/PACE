<!-- source-hash: f18734d51549 -->
# I/O 后端

[English](io-backends.md) · [运行时](README.zh.md)

## 概述

`io_backend` 选择 `io_context` 的 I/O 后端。各后端使用相同的套接字与协议 API。

| 头文件 | 包 config |
|:--|:--|
| `<pace/runtime/io_backend.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含；Linux 上的 io_uring 需要 `uring = true` |

- **Linux io_uring** 向环提交 TCP 读取、写入与接受连接，以及 UDP 收发。PACE 在运行时探测操作支持情况，
  不支持的操作走就绪路径。每个环有 256 个槽，用于将完成通知与待完成的操作匹配。若对应槽已被占用，新操作按完整 ID 存入映射表。
  在支持的内核上，一次接受连接的提交可以在取消前交付多个连接。
  设置 `PACE_URING_ACCEPT=single` 可对比单次接受连接的性能。
- **Windows IOCP** 提交重叠的 TCP 读取、写入、接受连接与发起连接，以及 UDP 收发。提交前会设置套接字的完成通知模式，
  同步成功的操作当场完成。就绪等待、接管的套接字和无法使用该模式的句柄使用套接字通知。
- **epoll、kqueue 和 WSAPoll** 报告就绪状态。等待结束后，PACE 重试非阻塞套接字操作。

采用套接字完成通知的后端会缓存一定数量的登记节点，供后续操作在前一次操作完成后复用。关闭或取消操作时，
上下文仍会跟踪该套接字上的所有待完成操作。

各后端的底层 `wait_*` 操作均报告就绪状态。设置 `PACE_URING_MODE=readiness` 或
`PACE_IOCP_MODE=readiness` 可以与同一后端的就绪式收发对比。在 Linux 上使用 io_uring 时，
`PACE_TCP_ZEROCOPY=uring` 为 PACE 创建的 TCP 套接字启用实验性的 `IORING_OP_SEND_ZC`，仅用于至少
64 KiB 的写入。每次写入都有独立的缓冲区释放通知。未启用此设置或内核不支持该操作时，使用普通发送。此前的 `msg` 设置也使用普通发送。
取消零拷贝写入会断开 TCP 连接，以释放排队的数据。
设置 `PACE_URING_MODE=multishot` 可在 QUIC 和 TCP 复制转发中试用由缓冲环提供缓冲区的多次接收。
每批接收的大小有限，缓冲环不可用时回退到单次完成。

## 概要

```cpp
#include <pace/runtime.hpp>

#include <iostream>

int main()
{
    pace::io_context io;                         // automatic：PACE_IO_BACKEND，否则使用平台默认值
    std::cout << to_string(io.backend()) << '\n';
    pace::runtime workers(2, pace::io_backend::automatic);
    std::cout << to_string(workers.context(0).backend()) << '\n';
}
```

不修改代码，为使用自动默认值的程序选择 io_uring：在 `add_requires` 中启用 `uring = true`，重新配置并构建，然后在运行时选择后端：

```sh
PACE_IO_BACKEND=io_uring ./your-server
```

## 类型

### `io_backend`

```cpp
enum class io_backend
{
    automatic,
    epoll,
    kqueue,
    wsapoll,
    io_uring,
    iocp
};
```

| 值 | 平台 | 说明 |
|:--|:--|:--|
| `automatic` | 全部 | 若设置了 `PACE_IO_BACKEND` 则用它，否则用下面的平台默认值 |
| `epoll` | Linux | Linux 上的默认值 |
| `kqueue` | macOS、FreeBSD | 这些平台上的默认值 |
| `wsapoll` | Windows | IOCP 通知不可用时的后备；32 位构建总是使用它 |
| `io_uring` | 以 `uring = true` 构建的 Linux | 只能显式选择 |
| `iocp` | 64 位 Windows，build 20348 或更新 | 可用时为 Windows 上的默认值 |

该值传给 `io_context` 和 `runtime` 的构造函数。`io_context::backend()` 报告实际使用的后端，不会是 `automatic`。

### 选择规则

1. 构造函数参数不是 `automatic` 时选择对应的后端。在以 `uring = true` 构建的 Linux 上，
   io_uring 初始化失败时回退到 epoll。构建未包含所选后端时，构造抛出带 `std::errc::not_supported` 的
   `std::system_error`。
2. 参数为 `automatic` 时读取环境变量 `PACE_IO_BACKEND`。接受的值是枚举名（`automatic`、`epoll`、`kqueue`、
   `wsapoll`、`io_uring`、`iocp`），所指的后端随后按第 1 步处理。其他任何值都会在构造时抛出 `std::invalid_argument`。
3. 否则使用平台默认值：Linux 上为 epoll，macOS 和 FreeBSD 上为 kqueue，Windows 上若系统支持 socket 通知则为 IOCP，
   否则为 WSAPoll。

## 函数

### `to_string(io_backend)`

```cpp
[[nodiscard]] constexpr std::string_view to_string(io_backend value) noexcept;
```

`value` 的小写名称，与 `PACE_IO_BACKEND` 接受的字符串相同：`"epoll"`、`"kqueue"`、`"wsapoll"`、`"io_uring"`、
`"iocp"` 或 `"automatic"`。通过实参依赖查找找到：`to_string(io.backend())`。

## 错误

| 错误 | 时机 |
|:--|:--|
| `std::invalid_argument` | `PACE_IO_BACKEND` 是未知名称 |
| `std::system_error(not_supported)` | 显式选择的后端不可用：未使用 `uring = true` 或不在 Linux 上的 io_uring、不在 Windows 上或 32 位构建或早于 build 20348 的 IOCP，或其他平台的原生后端 |
| `std::system_error`（原生错误码） | 内核拒绝创建所选的平台轮询器或其后备轮询器 |

PACE 不会替你修改系统限制。

## 线程与并发

每个 context 拥有自己的轮询器：一个 epoll 或 kqueue 描述符、一个 io_uring 环或一个完成端口，外加一个唤醒通道
（Linux 上为 eventfd，kqueue 用户事件，Windows 上为 `PostQueuedCompletionStatus`），供其他线程上的 `spawn`、`post`
和 `stop` 使用。没有辅助线程轮询 socket。[`io_context`](io-context.zh.md#线程与并发) 每个 context 一个线程的规则
适用于所有后端。

在 Linux 上，工作线程第一次等待时才向 io_uring 提交 eventfd 的就绪订阅。在此之前发来的通知会保留在 eventfd 中。
PACE 请求使用协作式完成处理，让忙碌的工作线程在进出内核时收取完成通知。如果内核拒绝这些标志，PACE 会以常规参数重新创建环。

使用 epoll 的持久订阅时，单次等待最多收取已注册描述符数量一半的事件，批次容量至少为一。这样，刚得到处理的连接再次被选中前，
其他已就绪的连接也有机会得到处理。工作线程空闲时仍可无限期阻塞。

## 生命周期与所有权

context 在 socket 第一次等待时注册它，并保留该注册直到 socket 被取消或释放。当你拥有原始 socket 时：

- `io_context::cancel(fd)` 中断其等待并保持它打开；之后可以再次等待它。
- `io_context::release_socket(fd)` 应在关闭它之前立即调用。它取消等待，并丢弃后端的注册和 context 对该编号的记录。
  epoll 和 kqueue 都会在等待完成后保留注册，而内核在描述符关闭时移除它。因此 `wait_readable`、`wait_writable` 和
  `wait_ready` 每次等待都重新向后端注册：没有调用它就关闭的描述符，以及之后复用其编号的新描述符，仍能被正确等待。
  第三方代码关闭描述符之后再调用 `release_socket(fd)`，同样会重置这份记录。这个调用仍然负责的事情见
  [关闭等待过的描述符](io-context.zh.md#关闭等待过的描述符)。

PACE 套接字在关闭时取消正在执行的操作。完成式 I/O 在收到内核的最终完成通知后才恢复协程，关闭时也会等该套接字的
所有完成通知处理完毕后再释放底层句柄。请在协程返回前保持套接字对象和借用的缓冲区有效。就绪注册具有带代数的键，
用来在描述符被复用后丢弃迟到的事件。epoll 下，处理器读完一个套接字的数据、转而等待另一个套接字时，
可以保留原有的就绪订阅。如果某个方向再次就绪却没有等待者，反应器便撤销该方向的订阅，以免反复唤醒。

停止上下文时会排空未完成的套接字操作，`run()` 抛出异常时也会执行此步骤。
如果 io_uring 报告完成通知丢失，`run()` 会报告环的致命错误。由于无法确认相关操作已经结束，上下文会保留未完成的请求及其存储。

`fork()` 后请在子进程中创建新的上下文。在继承的上下文上调用 `run()` 会抛出
`std::errc::operation_not_permitted`，epoll、kqueue 和 io_uring 都是如此。子进程与父进程共享同一个 epoll 实例和环，
而 kqueue 不会被继承，所以继承来的上下文在子进程中不会触碰轮询器：释放 socket、`stop()` 和析构既不改动父进程的注册，
也不影响复用了队列编号的描述符。只关闭自己的副本然后调用 `exec` 或 `_exit` 的子进程不需要做别的事。

在 Linux 上，每个轮询器用一个私有内存页记录归属，内核在 fork 时将子进程中的该页清零。注册、等待、提交、唤醒和清理时
通过读取标记检查归属。如果内核或进程策略不允许设置该页，则改用 `getpid()` 比较进程号。macOS 和 FreeBSD 比较一个 fork
计数，它由 `pthread_atfork` 处理函数在子进程中递增，因此不运行这些处理函数而创建的子进程不会被识别出来。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| 默认值 | `io_backend::automatic` |
| Linux 默认 | epoll，使用持久的水平触发兴趣 |
| macOS / FreeBSD 默认 | kqueue，使用持久的水平触发读写过滤器 |
| Windows 默认 | IOCP（64 位，build 20348+），否则 WSAPoll |
| io_uring 提交环 | 每个 context 256 项；这是提交的批大小，不是连接数上限 |
| io_uring 内核要求 | `IORING_FEAT_NODROP` |
| io_uring 轮询 | 一次性，因此同样的负载可能比 epoll 需要更多提交 |
| IOCP socket | Microsoft Winsock 提供程序的 socket；一次性水平触发注册 |
| 每次轮询的就绪事件 | 256 |

Linux 默认使用 epoll。显式选择 io_uring 即可使用完成式收发。测试程序 `pace_iocp_diagnostic`
绕过 PACE 的轮询器直接调用 Windows API；IOCP 仅支持 64 位的限制就来自它的结果：在 WoW64 下，
所有 32 位注册都以 `WSAEINVAL` 失败。

## 参见

- [`io_context`](io-context.zh.md) 与 [`runtime`](runtime.zh.md)：接受后端参数的构造函数
- [构建选项](../build-options.zh.md)：`uring`
- [平台支持](../platform-support.zh.md)
- [HTTP 网关性能](../../performance/http-gateway.zh.md)
- Microsoft：[Winsock socket 状态通知](https://learn.microsoft.com/en-us/windows/win32/winsock/winsock-socket-state-notifications)
  与 [`SOCK_NOTIFY_REGISTRATION`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/ns-winsock2-sock_notify_registration)；
  [liburing](https://github.com/axboe/liburing)
