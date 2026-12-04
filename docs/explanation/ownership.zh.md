<!-- source-hash: 1390f1b12533 -->
# 所有权与生命周期

[English](ownership.md) · [设计说明](README.zh.md)

PACE 从不在你背后让某个对象继续存活。套接字、缓冲区和处理函数上都没有隐藏的引用计数：谁持有一个值，谁就拥有它，
借用在类型上一目了然。少数有意共享状态的句柄会在类型和文档中写明（见[下文](#有意共享的句柄)）。本页解释由此得出的规则，以及这些规则能避免的错误。规则本身汇总在
[运行时参考](../reference/runtime/README.zh.md)中；具体机制见[架构](architecture.zh.md#任务与对象所有权)。

## 为什么要显式所有权

隐式共享（每个连接都包一层 `shared_ptr`，回调再把它捕获进去）用起来方便，但每次交接都要一次原子加减，每个对象
都要一次堆分配，更糟的是，没人能从代码里读出对象的生命周期。一个“只要还有人引用它就一直存活”的连接，其关闭
顺序是偶然决定的。PACE 改用协程帧：服务某个连接的任务，其协程帧拥有套接字、缓冲区和解析出的请求；任务结束时，
它们按确定的顺序被销毁。

## 任务是惰性的，只能消费一次

调用协程函数会创建它的协程帧，但什么也不执行。任务在被等待或被 spawn 时才开始运行，而这两种做法都会消费它。
`task` 只能移动，左值形式的任务不能被等待：

```cpp
auto pending = stream.read_some(buffer);
co_await std::move(pending);   // 显式写出：这个任务在这里被用掉
```

`task_group::spawn` 返回的 `join_handle` 遵循同样的规则：等待它会把子任务的结果移出，所以写作
`co_await std::move(handle)`。

正是惰性让其余一切变得可预测：在所有者做出决定之前什么都不会运行，所以永远不会有任务抢在本该拥有其结果的代码
前面跑起来。

## 协程帧拥有什么

**按值**传递的参数被复制或移动进协程帧，与任务同样长寿。按引用、指针、`std::span` 或 `std::string_view` 传递的
参数则不然：协程帧只持有引用，被引用的对象必须比任务活得久。

```cpp
pace::task<void> send(pace::tcp::stream& stream, std::string_view text);

std::string greeting = make_greeting();
co_await send(stream, greeting);          // 没问题：greeting 比被等待的任务活得久

auto task = send(stream, make_greeting()); // 错误：临时字符串在这一行就销毁了，
co_await std::move(task);                  // 早于这个惰性任务第一次运行
```

由于任务是惰性的，“参数在调用期间有效”是不够的：它必须一直有效，直到任务结束。拥有所有权的参数则根本不存在这个
问题。PACE 自己的 API 两种都提供：`stream.write_all(pace::as_bytes(text))` 借用数据，应当立即等待；而
`pace::write(stream, std::string)` 拥有自己的字节，可以先存起来，也可以 spawn。同样的规则也适用于 `pace::as_bytes`
视图本身：它指向 `text` 内部，因此先存起来的 `stream.write_all(pace::as_bytes(make_greeting()))` 任务与上面的
`send` 例子有同样的错误。

## 协程 lambda

lambda 的捕获存放在闭包对象里，而不是协程帧里。如果闭包是一个临时对象，协程在第一次挂起之后读到的就是已经销毁的
捕获：

```cpp
io.spawn([&config]() -> pace::task<void> { co_await serve(config); }());  // 错误：闭包在分号处就销毁了
```

优先使用带值参数的具名协程函数。在用 lambda 更方便的地方，把它交给会保管它的东西：`pace::run(lambda)` 会持有这个
可调用对象直到关闭完成，这也是它接受 lambda 本身而不是 `lambda()` 的原因。

## 套接字与监听器

- 只要套接字或监听器上还有挂起的操作，它就必须保持地址不变：在它的所有操作完成之前，不要移动或销毁它。
- 在它自己的上下文上关闭它。`close()` 会取消它尚未完成的操作，这些操作以 `std::errc::operation_canceled` 恢复；
  等它们展开之后再销毁对象。
- 在所有传输上，`close()` 都是中止式的，从不冲刷数据。要有序地结束，使用 `close_gracefully()`，
  或者先 `shutdown_write()`（QUIC 为 `finish_write()`）再把对端的数据读完。
- `io_context` 必须比在它上面创建的每个套接字、监听器和定时器活得久。
- 因此应用的拆除顺序是：停止上下文，join 运行它的线程，销毁套接字和监听器，销毁上下文。`pace::run` 和
  `runtime::run` 会替你完成前两步。

## 被移走的句柄

每个只能移动的句柄（套接字、流、监听器、连接、任务、join handle、定时器句柄）在被移走之后都是空的。被移走的对象
只能被销毁、被赋值，或者在有这些成员时调用 `is_open()` 或 `close()`；这些调用从不崩溃，`close()` 什么也不做。
对被移走的对象做其他任何事都是程序错误，而不是会被报告的错误。

## 选项只借用，长期存在的对象持有

选项结构体从不持有引用。操作只借用的大型配置以 `const T*` 字段传入（`tls::config`、`proxy::chain`、
`quic::transport_options`）：被指向的对象必须比操作活得久，空指针选择文档规定的默认值。连接池、监听器和服务端
比创建它们的调用活得更久，它们会复制或持有自己保留的配置：`http2::client_options::proxy` 只为一次 URL 调用借用
一条链，而 `http::pool_options::proxy` 是 `std::optional<proxy::chain>`，客户端会保留它的副本，对 TLS、QUIC 和 DNS
设置也是如此。`proxy::connect_options::proxy` 通过
`std::reference_wrapper` 借用链，它只能绑定具名的链，因为代理版重载没有直连模式。

## 结果拥有自己的数据

返回数据的调用都按值返回：直接客户端返回一个完整的 `response`，`udp::exchange` 返回数据报，`pace::run` 返回入口
任务的值。返回的任何东西都不会指向已经停止的上下文，或者将被复用的缓冲区。视图（`std::span`、`std::string_view`）
要么是参数，由调用者控制其生命周期；要么是指向调用者所拥有对象内部的访问器结果，在该对象存活且未被修改期间有效。
少数访问器在文档中规定了更窄的有效范围：

- `snapshot::get()` 返回的引用在调用它的协程下一次挂起之前有效；
- `task_group::own()` 返回的引用在任务组的作用域 join 完它的子任务之前有效；
- `io_context::find_local_state()` 返回的指针在上下文销毁之前有效。

## 有意共享的句柄

下面这些类型按设计在副本之间共享状态，共享正是它们的用途：

- `channel` 和 `snapshot`：副本是同一个队列或同一个已发布值的句柄；
- `cancellation_source` 和 `cancellation_token`：副本观察同一个取消状态；
- 许多连接同时使用、通过 `std::shared_ptr` 持有的配置：密码学身份与信任库、ECH 密钥、ClientHello 模板，以及
  TCP 流收到的 `proxy_protocol::header`；
- `dns::cache`，其副本是 runtime 各 worker 共享的同一缓存；`proxy::policy_callback`，其副本共享同一个存储的可调用对象
  （进行中的调用会让它保持存活）；
- `http::handler`，其副本（每个被服务的连接一个）共享同一个可调用对象，每个已经开始的调用都会让它保持存活。

其余一切都只有单一所有者。

## 工作线程之间的共享状态

HTTP 处理函数和其他回调按值存放在使用它们提供服务的任务里。这些处理函数通过引用或指针访问的状态，例如缓存或
计数器，属于应用自己；多个工作线程同时使用时，它的同步也由应用负责：PACE 不会替你加任何锁。优先使用每个工作线程
各自的状态，这样不需要锁，只共享必须共享的部分。

## 参见

- [执行模型](execution-model.zh.md)
- [运行时参考](../reference/runtime/README.zh.md)、[`task`](../reference/runtime/task.zh.md)
- 教程：[任务与定时器](../tutorial/04-tasks-and-timers.zh.md)
