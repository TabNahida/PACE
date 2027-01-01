<!-- source-hash: 76ddf468f52c -->
# `pace::io_context`

[English](io-context.md) · [运行时](README.zh.md)

## 概述

一个 `io_context` 就是由一个线程运行的一个反应器：它拥有原生 I/O 后端、就绪协程队列、投递回调队列，
以及它所运行的 task 的定时器。

| 头文件 | 包 config |
|:--|:--|
| `<pace/runtime/io_context.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含 |
| `<pace/runtime/platform.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含 |
| `<pace/runtime/resource_profile.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含 |

大多数程序不需要直接创建它：[`pace::run`](run.zh.md) 为一个入口 task 创建新的 context，
[`pace::runtime`](runtime.zh.md) 为每个工作线程持有一个。需要自己控制运行线程和生命周期时，再自行创建
`io_context`。socket、listener、定时器和等待都只属于一个 context。

投递、定时器和取消回调可以移动捕获独占资源，例如 `std::unique_ptr`。队列持有回调直至执行或取消。

## 概要

```cpp
#include <pace/runtime.hpp>

#include <chrono>

using namespace std::chrono_literals;

pace::task<void> tick(pace::io_context& io)
{
    co_await io.sleep_for(10ms);
    io.stop(); // 队列排空后 run() 返回
}

int main()
{
    pace::io_context io;
    auto guard = io.call_after(1s, [&io] { io.stop(); }); // 持有句柄才能保持定时器有效
    io.spawn(tick(io));
    io.run();
}
```

## 类型

### 资源档位

`resource_profile` 为单个 context 选择缓存预算和唤醒行为，与 I/O 后端独立。
`default_resource_profile()` 返回编译进运行时库的默认值。用
[`--resource_profile`](../build-options.zh.md) 设置构建默认值，也可在创建 context 或多线程 runtime 时指定档位。
`pace::run` 使用构建默认值。`to_string(resource_profile)` 返回 Xmake 使用的字符串。

| 档位 | Xmake 取值 | 行为 |
|:--|:--|:--|
| `resource_profile::throughput` | `throughput`（默认） | 为持续流量保留最大的缓存和接收批次。 |
| `resource_profile::balanced` | `balanced` | 保留吞吐档的帧缓存，限制大量连接和端口占用的存储，适合短间隔突发流量。 |
| `resource_profile::low_memory` | `low-memory` | 尽量减少缓冲留存。反复突发时可能增加复制和分配次数。 |
| `resource_profile::low_cpu` | `low-cpu` | 适合 CPU 受限的设备，减少唤醒、计时器操作、UDP 分配和 DNS 系统调用。 |

| 资源 | throughput | balanced | low-memory | low-cpu |
|:--|--:|--:|--:|--:|
| 每个反应器的帧缓存 | 128 KiB | 128 KiB | 32 KiB | 128 KiB |
| 每个 worker 的缓存检查周期 | 2 秒 | 1 秒 | 500 毫秒 | 4 秒 |
| Linux QUIC 原生批收槽数，每槽 64 KiB | 8 | 4 | 2 | 8 |
| 突发期间每个 worker 可额外使用的 QUIC 发送块数，每块 64 KiB | 8 | 8 | 0 | 8 |
| 每端口已完成发送的 QUIC 包缓存数，每个最多 2 KiB | 64 | 32 | 8 | 64 |
| HTTP/3 连接本地每个池的空闲节点上限 | 16 | 8 | 2 | 16 |
| HTTP/3 服务端每个 worker 的每个共享池的空闲节点上限 | 64 | 64 | 0 | 64 |
| UDP 可收缩报文长度占容量的最大比例 | 关闭 | 1/16 | 1/4 | 默认 64 KiB 容量下为 1/4 |
| 每线程复用 UDP 默认接收窗口 | 否 | 否 | 是 | 是 |
| 明文 HTTP/2 的 64 KiB 读缓冲 | 每连接一份 | 共享 | 共享 | 每连接一份 |
| 排空后立即释放已清空且超过 16 KiB 的 HTTP/2 缓冲 | 否 | 否 | 是 | 否 |
| TLS 完整复制输入后的记录缓冲 | 保留 | 归还 | 归还 | 保留 |
| WebSocket 初始预读大小 | 8 KiB | 4 KiB | 2 KiB | 8 KiB |
| WebSocket 收缩预读缓冲前的连续小数据帧数 | 16 | 4 | 固定大小 | 16 |
| DNS over TCP 单次写入最多合并的排队请求数 | 1 | 4 | 1 | 8 |
| DNS over TCP 排队回复预读 | 关闭 | 关闭 | 关闭 | 4 KiB |

小型协程帧和符合条件的分配器节点共享帧缓存。从 32 到 4,096 字节共分 29 档，相邻的两个二次幂之间等分为四档。
空闲块按向上取整后的容量计入缓存预算。更大的分配绕过缓存。启用 sanitizer 时禁用缓存。
worker 按需扩容，最多保留表中预算。空闲块至少一个完整检查周期未被复用才会释放。
worker 分批回收，长连接完全静默时也会按期唤醒。待回收的缓存排空后，维护唤醒随之停止。
分配器决定何时把释放的页面归还给操作系统，因此进程的常驻内存可能稍后才会下降。

自行管理分配器的应用可在 worker 启动回调里调用 `this_context().set_idle_reclaimer(fn)`。
`fn` 是一个快速返回、不阻塞的 `void() noexcept` 函数。一次检查排空所有受监测的缓存后，
worker 最多在当前线程调用一次 `fn`。就绪任务优先，只有在 worker 可以休眠且收件箱为空时才会调用。
重新登记缓存、更换或禁用回调会取消待处理的通知。
此功能默认关闭，注册回调不会单独启动定时器。若分配器回收页面开销较大，请先检查下一次突发时的延迟。

各协议共用 worker 的检查周期。每个 worker 最多保留一个已写完的 HTTP/1 流水响应批次。
使用预提交读取时，若单个请求没有正文、头部不超过 192 字节且没有后续数据，接收窗口可缩小至 240 字节。
持续收到流水请求时，窗口会重新增大。已提交的读取在完成前一直持有缓冲，即使连接已空闲。

HTTP/2 的流和写入都结束后，空闲一个检查周期即可回收已清空的解析和输出缓冲。
HTTP/2 和 HTTP/3 会淘汰未使用的响应头缓存，保留各连接的压缩状态。
HTTP/3 服务端在同一 worker 的连接间共享三个池，分别用于请求、QUIC 流句柄和 HTTP/3 帧处理。
优先级调度器仍使用连接自己的池。客户端和低内存档的服务端保留每连接四个池。
各池按需增长，只复用对象销毁后留下的存储空间。

HTTP/3 流节点和 QUIC 发送节点按周期内最少的空闲节点数收缩。每个 worker 的 QUIC 发送历史池和帧池各自最多
保留 2,048 个空闲节点，按需增长。节点复用前会先释放持有的载荷。
使用原生批量发送时，每个 worker 有 4 个
64 KiB 的 QUIC 常规发送块，每端口最多占用其中 2 个。大包持续积压时可共享表中的额外发送块。
这些块按需分配，仍有数据包引用时不会回收。有额外发送块的档位在这些块全部占用时，可以为连续的满尺寸
STREAM 包临时分配 64 KiB 的共享块。每 44 个入队数据报最多新增一块，在途引用释放后直接归还，不进入空闲池。
其他包仍可使用单包缓冲，排队上限和发包节奏保持不变。

QUIC 单包和 multishot 接收仍使用各自的缓冲区。空闲池预算不限制活跃流、待发包或流控窗口。
进程总内存还取决于其他分配。

UDP 的 `receive` 和 `async_exchange` 在容量至少 4 KiB 且报文长度不超过表中比例时尝试收缩存储。
使用 64 KiB 窗口时，低内存和低 CPU 档将不超过 16 KiB 的报文复制到按实际长度分配的结果里，每线程复用一个备用窗口。
等待套接字就绪时可以归还窗口。IOCP 和 io_uring 需要持有已提交的缓冲直到操作完成。更大的报文直接接管窗口。
接收上限、截断标记和调用方提供的缓冲区保持不变。

均衡和低内存档在 HTTP/2 的 TCP 驱动完成每批同步读取后归还读缓冲。低内存档还会在所有流结束、发送完毕后释放已清空的大型解析和输出缓冲。
这两档下 TLS 的 `read_some` 将完整复制的记录缓冲交回工作线程复用。部分读取和借用视图保留所需存储，直到数据耗尽或下一次读取使视图失效。

WebSocket 把加上 14 字节预留帧头后能装入初始缓冲区的数据帧计作小帧，不计控制帧。
均衡档在连续四次小写入后收缩发送缓冲。低内存档对普通数据帧保持 2 KiB 预读，将大负载直接读入消息存储，
写完即释放过大的发送缓冲。连续突发时可能增加分配次数。
DNS 只合并已排队的请求，合并后的帧总长上限为 16 KiB，超过此值的单条查询独立发送。
低 CPU 档用 512 字节缓冲开始 TCP 读取，多条查询等回复时按需使用 4 KiB 窗口。更大的回复单独读完。

低 CPU 档仅在反应器即将阻塞或已阻塞时才因跨线程投递唤醒轮询器。最后一个 HTTP/1 写操作结束时取消发送检查。
在就绪后端上，普通 TCP 短响应可直接写完时省去计时器操作。发生短写或阻塞时仍启用发送超时。
[档位基准](../../../benchmarks/components.md#resource-profiles)可测量每次操作的 CPU 时间、吞吐、尾延迟和常驻内存。该档位不设置 CPU 配额。

### `io_context`

```cpp
class io_context
{
public:
    explicit io_context(io_backend selected = io_backend::automatic);
    io_context(io_backend selected, resource_profile profile);
    [[nodiscard]] runtime* worker_runtime() const noexcept;
    [[nodiscard]] io_backend backend() const noexcept;
    [[nodiscard]] resource_profile profile() const noexcept;
    void set_idle_reclaimer(void (*reclaim)() noexcept);
    ~io_context();
    io_context(const io_context&) = delete;
    io_context& operator=(const io_context&) = delete;

    [[nodiscard]] std::shared_ptr<void> local_state(
        std::shared_ptr<const void> key,
        pace::unique_function<std::shared_ptr<void>()> create
    );
    [[nodiscard]] void* find_local_state(const void* key);
    void spawn(task<void> work);
    void post(pace::unique_function<void()> work);
    void run();
    void stop() noexcept;
    [[nodiscard]] bool stopped() const noexcept;
    [[nodiscard]] static io_context* current() noexcept;
    void release_socket(native_socket_type fd) noexcept;
    void cancel(native_socket_type fd) noexcept;

    class timer_handle;
    [[nodiscard]] timer_handle call_at(std::chrono::steady_clock::time_point deadline, pace::unique_function<void()> callback);
    template <class Rep, class Period>
    [[nodiscard]] timer_handle call_after(std::chrono::duration<Rep, Period> duration, pace::unique_function<void()> callback);

    class cancellation_handle;
    [[nodiscard]] cancellation_handle on_cancel(cancellation_token, pace::unique_function<void(std::error_code)>);

    struct io_awaiter;
    io_awaiter wait_readable(native_socket_type fd) noexcept;
    io_awaiter wait_writable(native_socket_type fd) noexcept;
    io_awaiter wait_ready(native_socket_type fd) noexcept;
#ifdef _WIN32
    struct handle_awaiter;
    handle_awaiter wait_handle(HANDLE object) noexcept;
#endif

    struct timer_awaiter;
    template <class Rep, class Period>
    timer_awaiter sleep_for(std::chrono::duration<Rep, Period> duration) noexcept;

    struct yield_awaiter;
    yield_awaiter yield() noexcept;
};
```

context 既不能复制，也不能移动。

#### 构造与析构

| 成员 | 行为 |
|:--|:--|
| `io_context(selected)` | 为 `selected` 创建轮询器；`automatic` 会先查看 `PACE_IO_BACKEND`（见 [I/O 后端](io-backends.zh.md)）。无法创建原生轮询器或后端不可用（`std::errc::not_supported`）时抛出 `std::system_error`，`PACE_IO_BACKEND` 取值未知时抛出 `std::invalid_argument`。 |
| `io_context(selected, profile)` | 为这个 context 覆盖构建默认档位，未知档位抛出 `std::invalid_argument`。 |
| `profile()` | 返回构造时确定的资源档位，可从任意线程读取。 |
| `set_idle_reclaimer(reclaim)` | 替换当前 worker 的分配器回收回调。传入 `nullptr` 可关闭。在该 context 的运行线程之外调用会抛出 `std::logic_error`。 |
| `worker_runtime()` | 把本 context 作为其工作线程之一持有的 [`runtime`](runtime.zh.md)；独立的 context 返回 `nullptr`。 |
| `backend()` | 实际使用的后端，不会是 `automatic`。 |
| `~io_context()` | 请求停止，取消已注册的等待，然后依次销毁排队的 task 和回调、仍持有的根任务协程帧以及 `local_state` 服务。不会运行尚未开始的协程体。它不会 join 线程：`run()` 必须已经返回。 |

#### 提交与运行

| 成员 | 行为 |
|:--|:--|
| `spawn(work)` | 接管一个根任务并调度它。协程体不会在 `spawn` 内部内联运行。空 task 被忽略。线程安全，可在 `run()` 之前或期间调用。context 停止后抛出 `std::system_error(operation_canceled)`。 |
| `post(work)` | 把回调排入队列，在本 context 上运行，从不内联执行。线程安全。函数为空时抛出 `std::invalid_argument`，停止后抛出 `std::system_error(operation_canceled)`。 |
| `run()` | 在调用线程上运行 context，直到请求了 `stop()` 且排队的工作已排空，然后重新抛出记录的第一个错误。空闲的 context 会一直等待：既没有 work guard，也没有“没有工作就返回”。若本线程已在运行某个 context（嵌套运行）、另一线程正在运行本 context，或本 context 已经运行过，则抛出 `std::logic_error`。 |
| `stop()` | 请求永久停止。线程安全、幂等、不等待。它唤醒轮询器，但不关闭 socket。 |
| `stopped()` | 是否已请求停止。线程安全。为 `true` 并不表示 `run()` 已经返回。 |
| `current()` | 调用线程上正在由 `run()` 执行的 context，或 `nullptr`。 |

请求停止后，context 会取消所有已注册的就绪等待和定时器（它们以 `operation_canceled` 恢复），派发其 `on_cancel`
注册，丢弃尚未触发的回调定时器，并继续运行就绪协程和投递回调，直到所有队列为空。排空期间恢复的协程会观察到停止，
应当尽快结束；此时 `spawn` 和 `post` 已经拒绝新工作。context 不能重新启动。

#### context 本地服务

| 成员 | 行为 |
|:--|:--|
| `local_state(key, create)` | 返回以地址 `key.get()` 存放的服务，首次调用时用 `create` 创建。context 持有 `key` 和值直到自身销毁；值可以拥有 socket。key 为空、`create` 为空或其结果为空时抛出 `std::invalid_argument`，停止后抛出 `std::system_error(operation_canceled)`。 |
| `find_local_state(key)` | 返回 `key` 对应的值或 `nullptr`，不改变引用计数。指针在 context 销毁前一直有效。停止后抛出 `std::system_error(operation_canceled)`。 |

两者都必须在运行本 context 的线程上调用（否则抛出 `std::logic_error`）。它们用于有界的、按 context 划分的服务，
例如连接池，而不是每个请求的数据。整个 runtime 范围的对应物是 [`runtime::shared_state`](runtime.zh.md)。

#### 原始描述符

| 成员 | 行为 |
|:--|:--|
| `cancel(fd)` | 注销该描述符上挂起的等待，并以 `operation_canceled` 恢复它们。未知描述符不做任何事。它不关闭描述符，也不停止 context，之后仍可再次等待该描述符。 |
| `release_socket(fd)` | 先 `cancel(fd)`，再丢弃后端对它的注册。它接受任何等待过的描述符，不限于 socket。自行关闭原始描述符前立即调用它；见[关闭等待过的描述符](#关闭等待过的描述符)。 |

两者都是 `noexcept`，因为它们用于关闭和析构路径；它们必须在 context 的线程上运行，或在没有线程运行它时
（`run()` 之前或返回之后）调用。在其他线程上，用 `post` 投递一个调用它们的回调。PACE 自己的 socket 类型会自动完成
这些操作。恢复等待可能需要为就绪队列分配内存；如果分配失败，会调用 `std::terminate`。

### `io_context::timer_handle`

```cpp
class timer_handle
{
public:
    timer_handle() noexcept = default;
    ~timer_handle();
    timer_handle(timer_handle&&) noexcept;
    timer_handle& operator=(timer_handle&&) noexcept;
    timer_handle(const timer_handle&) = delete;
    timer_handle& operator=(const timer_handle&) = delete;
    void cancel() noexcept;
};
```

`call_at` 或 `call_after` 创建的一个回调定时器的所有者。句柄存在期间定时器保持有效。`cancel()`、析构，
以及对已持有定时器的句柄进行移动赋值，都会立即撤销定时器并销毁回调（连同其捕获）。句柄可以比 context 活得更久，
此时取消它不做任何事。

### `io_context::cancellation_handle`

```cpp
class cancellation_handle
{
public:
    cancellation_handle() noexcept = default;
    ~cancellation_handle();
    cancellation_handle(cancellation_handle&&) noexcept;
    cancellation_handle& operator=(cancellation_handle&&) noexcept;
    cancellation_handle(const cancellation_handle&) = delete;
    cancellation_handle& operator=(const cancellation_handle&) = delete;
    void cancel() noexcept;
};
```

一个 `on_cancel` 注册的所有者。`cancel()`、析构，以及对有效句柄进行移动赋值，都会注销回调；届时尚未运行的回调永远不会运行。
句柄可以比 context 活得更久。

### `io_context::io_awaiter`、`timer_awaiter`、`yield_awaiter`

```cpp
struct [[nodiscard]] io_awaiter;      // opaque
struct [[nodiscard]] timer_awaiter;   // opaque
struct [[nodiscard]] yield_awaiter;   // opaque
```

它们是 `wait_*`、`sleep_for` 和 `yield` 的返回值，并且是不透明的：唯一受支持的用法是在所属 context 上立即
`co_await` 返回的对象一次，挂起期间不要移动它。它们的成员、构造函数和布局不属于 API。它们带有 `[[nodiscard]]`，
因此漏写 `co_await` 的调用会产生警告。

- `wait_*` 与 `sleep_for`：如果 context 已经停止，这次 await 不挂起，直接以 `operation_canceled` 失败。否则等待会
  取用正在 await 的 task 的令牌；令牌已被取消则立即失败，挂起期间令牌被取消则以令牌的错误失败，context 停止则以
  `operation_canceled` 失败。
- `yield`：总是挂起，并把协程放到就绪队列末尾；若 task 的令牌已被取消或 context 已停止，恢复时抛出异常。

### `scheduler_access`

```cpp
struct scheduler_access
{
    static void schedule(io_context& io, std::coroutine_handle<> handle);
};
```

供任务组使用的实现支持：把一个挂起的协程放入 `io` 的就绪队列。必须在运行 `io` 的线程上调用。
它不能用来从其他线程恢复协程；那种情况请用 `post`。

### 平台类型

```cpp
// <pace/runtime/platform.hpp>
using native_socket_type = int;            // std::uintptr_t on Windows
inline constexpr native_socket_type invalid_socket = static_cast<native_socket_type>(-1);
```

`native_socket_type` 是所有就绪等待和 PACE socket 使用的描述符类型：POSIX 文件描述符，或 Windows 上的
`SOCKET` 值。`invalid_socket` 表示“没有 socket”；等待它会以 `std::errc::bad_file_descriptor` 失败。

## 函数

### 就绪等待

```cpp
io_awaiter wait_readable(native_socket_type fd) noexcept;
io_awaiter wait_writable(native_socket_type fd) noexcept;
io_awaiter wait_ready(native_socket_type fd) noexcept;
```

`co_await io.wait_readable(fd)` 挂起到描述符可读（或报告错误、流结束）；`wait_writable` 对应可写；
`wait_ready` 挂起到任一方向可以推进，即使两个方向同时就绪也只恢复一次。它们不传输字节，也不返回就绪掩码：
等待结束后重试非阻塞操作。它们不拥有描述符，描述符必须保持打开、身份不变，直到等待结束。
PACE 的 TCP 和 UDP 类型会替你完成这个循环。

#### 关闭等待过的描述符

关闭一个等待过的描述符之前，立即调用 `release_socket(fd)`。它以 `operation_canceled` 结束挂起的等待，移除后端的注册，
并丢弃 context 对该编号的记录。

没有调用它就关闭描述符，不会破坏之后的等待。`wait_readable`、`wait_writable` 和 `wait_ready` 每次调用都向后端注册，
所以编号被复用之后（无论是被你还是被 PACE 的 socket 复用），下一次等待会注册新的描述符。在 epoll 和 kqueue 上是这样
（那里的注册在等待结束后仍然保留），在其他后端上也是这样（它们每次等待都注册）。第三方库关闭描述符之后再调用
`release_socket(fd)`，同样会重置 context 的记录。有两件事仍然由你负责：

- 不要在描述符上还有挂起的等待时关闭它。内核会悄悄丢弃注册，这次等待永远不会完成；先用 `release_socket` 或 `cancel`
  结束它。
- 副本（来自 `dup`，或子进程继承的那一份）会让内核的注册在你关闭自己的编号之后继续存在。只有关闭之前的
  `release_socket` 能移除它。

每次等待都注册，在 epoll 和 kqueue 上多一次系统调用。PACE 自己的 socket 没有这个开销：它们总是先释放再关闭，
所以反应器复用它们的注册。

在 POSIX 上描述符不必是 socket：管道、终端、TUN 设备以及 Linux 的 `eventfd` 一族在每个后端上都可用。在 Windows 上
就绪等待只接受 Winsock socket，`wait_handle` 用来等待内核对象。这两者以及可等待的进程信号见
[句柄与信号](handles-and-signals.zh.md)。

### 定时器与让出

```cpp
template <class Rep, class Period>
timer_awaiter sleep_for(std::chrono::duration<Rep, Period> duration) noexcept;
yield_awaiter yield() noexcept;
```

`sleep_for` 在**调用**时而不是 await 时计算 `steady_clock` 截止时间，因此要立即 await。零和负时长已经到期，
但仍会挂起一轮，所以连续的零时长 sleep 不会让 context 看不到 `stop()`。超出时钟范围的时长饱和到其最大值。
定时器不会早于截止时间触发，但可能因为轮询精度、其他就绪工作或阻塞代码而延迟。

就绪队列用可复用的存储容纳前 64 个待恢复的协程。数量超过 64 时，后续协程进入溢出队列，仍按先进先出顺序恢复。

`yield()` 把协程移到就绪队列末尾：其他就绪协程、投递回调和 I/O 先获得执行机会。

### 回调定时器

```cpp
[[nodiscard]] timer_handle call_at(std::chrono::steady_clock::time_point deadline, pace::unique_function<void()> callback);
template <class Rep, class Period>
[[nodiscard]] timer_handle call_after(std::chrono::duration<Rep, Period> duration, pace::unique_function<void()> callback);
```

设置一个一次性回调，在 `deadline`（或 `duration` 之后，计算方式与 `sleep_for` 相同）于本 context 上运行。
它从不在 `call_at` 内部调用。截止时间相同的回调按注册顺序运行；到期的回调在运行前就被移除。
它抛出的异常按投递回调的方式处理。停止 context 会丢弃剩余回调而不调用它们。

可以在 context 的线程上注册，或在 `run()` 之前注册。回调为空时抛出 `std::invalid_argument`，context 停止后抛出
`std::system_error(operation_canceled)`。限定作用域的截止时间就是用回调定时器构建的：回调可以取消或关闭操作，
正常完成时只需丢弃句柄。

### 取消回调

```cpp
[[nodiscard]] cancellation_handle on_cancel(cancellation_token, pace::unique_function<void(std::error_code)>);
```

自定义 awaiter 的挂钩。`token` 被取消时，`callback` 以令牌的错误码（`operation_canceled` 或 `timed_out`）
**在本 context 上**运行，并应当恰好一次地完成或解除它所守护的等待。取消请求可以来自任何线程；
只有回调的执行被转移到 context 上。context 停止时，剩余的每个注册都会运行，错误码为令牌自身的错误码，
令牌没有错误时为 `operation_canceled`。

- 空令牌（`can_be_cancelled()` 为假）返回空句柄，不注册任何东西。
- 否则必须在 context 的线程上调用（否则抛出 `std::logic_error`）；context 停止后抛出
  `std::system_error(operation_canceled)`，回调为空时抛出 `std::invalid_argument`，令牌已被取消时抛出令牌的错误。
- 回调只在收到取消请求时触发。令牌的截止时间仅仅到期并不会触发它：这需要[操作边界](structured-concurrency.zh.md)
  设置的定时器，在截止时间到达时请求超时。
- 回调抛出的异常遵循下文反应器的错误策略。

### 平台辅助函数

```cpp
// <pace/runtime/platform.hpp>
inline void initialize_sockets();
#ifdef _WIN32
[[nodiscard]] inline SOCKET create_windows_socket(int family, int type, int protocol) noexcept;
#endif
```

在 Windows 上，`initialize_sockets()` 在每个进程中启动一次 Winsock 2.2（线程安全；退出时运行 `WSACleanup`），
`WSAStartup` 失败时抛出 `std::system_error`。在其他平台上它什么都不做。PACE 在创建任何 socket 前都会调用它；
只有直接使用原始 Winsock 函数之前才需要自己调用。
`create_windows_socket` 用 `WSASocketW` 创建可重叠、不可继承的 socket，与 PACE 在 Windows 上创建的所有 socket
一样；失败时返回 `INVALID_SOCKET`。

## 错误

| 错误 | 时机 |
|:--|:--|
| `std::logic_error` | 嵌套、并发或重复调用 `run()`；在未运行本 context 的线程上使用 `local_state`、`find_local_state`、`on_cancel`、就绪等待、定时器和 `yield`；同一描述符同一方向上出现第二个挂起等待（`wait_ready` 占用两个方向） |
| `std::system_error(operation_canceled)` | 停止后调用 `spawn`、`post`、`call_at`、`on_cancel`、`local_state`、`find_local_state`；context 停止或调用 `cancel(fd)` 时的所有挂起等待 |
| 带令牌错误码的 `std::system_error` | 所属 task 的令牌被取消的等待（`operation_canceled`，截止时间到期则为 `timed_out`） |
| `std::system_error(bad_file_descriptor)` | 等待 `invalid_socket` |
| `std::system_error`（原生错误码） | 创建轮询器或注册失败 |
| `std::invalid_argument` | `post` 函数、定时器回调或取消回调为空；`local_state` 参数无效；`PACE_IO_BACKEND` 取值未知 |

**反应器错误策略。** 从根任务、投递回调、回调定时器、`on_cancel` 回调或轮询器本身逃出的异常会被记录（第一个有效），
随后 context 停止，并在排空后由 `run()` 重新抛出。context 已在停止时逃出的、等于 `operation_canceled` 的
`std::system_error` 是关闭的预期结果，不会被记录。

## 线程与并发

每个 context 恰好由一个线程运行，所有涉及其 socket、定时器和等待的操作都在该线程上进行。线程安全的入口是
`spawn`、`post`、`stop` 和 `stopped`；`current` 按线程区分。`run()` 之前的构造和返回之后的清理可以在任意一个线程上进行：
`call_at` 和 `call_after` 可在 `run()` 之前调用，`cancel(fd)`、`release_socket(fd)` 和句柄的 `cancel()`
在之前或之后都可以调用。

每个描述符同时最多支持一个读方向和一个写方向的挂起等待。

协程或回调会一直运行到挂起或返回。CPU 密集循环和阻塞调用会占住整个 context：其上的其他 task、定时器和 I/O
都无法推进，关闭也要等它们返回才能完成。事件循环每一轮对每类工作只处理有限的一批（见下方限制），
避免某个繁忙来源饿死其他工作。

## 生命周期与所有权

- context 必须比绑定到它的每个 socket、listener、定时器句柄的使用和挂起操作活得更久，并且不能在 `run()` 执行期间销毁。
  先 join 运行它的线程，再销毁 socket 和 listener，最后销毁 context。
- `spawn` 持有根任务直到它结束；context 销毁时仍挂起的根任务随之销毁。
- 就绪等待借用描述符；`local_state` 持有其键和值直到销毁。
- `timer_handle` 和 `cancellation_handle` 持有各自的回调，可以比 context 活得更久。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| 默认后端 | `io_backend::automatic`（见 [I/O 后端](io-backends.zh.md)） |
| 每个 context 的线程数 | 1 |
| 每个 context 的运行次数 | 1 |
| 每个描述符的挂起等待 | 读方向 1 个 + 写方向 1 个 |
| 每轮处理的工作 | 投递回调、就绪协程、到期定时器、到期回调定时器、取消回调以及新提交的 task/回调，各最多 256 个 |
| 每次轮询的就绪事件 | 最多 256 个。epoll 使用持久订阅时，每批还受已注册描述符数量一半的限制，向下取整，至少为 1。 |
| 少量 I/O 就绪后继续处理本地工作 | 就绪的回调和协程合计不超过 8 个时，最多再处理两轮就重新轮询。显式调用 `yield()` 让 I/O 获得执行机会。 |
| 轮询超时精度 | 毫秒，向上取整 |

## 参见

- [`pace::run`](run.zh.md)：为一个入口 task 创建新的 context；`this_context`、`sleep_for`、`yield`
- [`pace::runtime`](runtime.zh.md)：每个工作线程一个 context
- [I/O 后端](io-backends.zh.md)：选择轮询器
- [结构化并发](structured-concurrency.zh.md)：令牌、截止时间以及 `on_cancel` 的使用场景
- [教程：工作线程](../../tutorial/08-workers-and-threads.zh.md) ·
  [优雅关闭](../../tutorial/09-graceful-shutdown.zh.md)
- [执行模型](../../explanation/execution-model.zh.md)
