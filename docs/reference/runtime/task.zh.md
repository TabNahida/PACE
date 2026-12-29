<!-- source-hash: bac025718923 -->
# `pace::task`

[English](task.md) · [运行时](README.zh.md)

## 概述

`pace::task<T>` 是惰性协程，只能移动，每个任务只有一个消费者。`task<T>` 产生一个 `T` 类型的值，
`task<void>` 只表示任务完成。

| 头文件 | 构建目标 | 构建选项 |
|:--|:--|:--|
| `<pace/runtime/task.hpp>`（也可用 `<pace/runtime.hpp>`） | `pace_runtime` | 始终包含 |

调用协程函数时会计算实参并创建任务。直到有协程等待它或上下文调度它时，协程体才开始执行。
根据谁需要接收结果，选择合适的启动方式。

| 调用 | 行为 |
|:--|:--|
| `co_await std::move(work)` | 在调用方的上下文中运行子任务，把结果交给等待它的协程。 |
| `io.spawn(std::move(work))` | 将 `task<void>` 作为根任务交给 `io` 持有并调度。`spawn` 不会当场执行协程体。 |
| `pace::run(std::move(work))` | 在新上下文中运行入口任务，将结果返回给同步调用方。 |
| `group.spawn(std::move(work))` | 用任务组的令牌调度子任务，返回 `join_handle<T>`。 |

## 概要

```cpp
#include <pace/runtime.hpp>

#include <chrono>
#include <cstddef>
#include <string>
#include <utility>

using namespace std::chrono_literals;

pace::task<std::string> greet(std::string name) // 协程帧持有 name。
{
    co_await pace::sleep_for(5ms);
    co_return "Hello, " + name;
}

pace::task<std::size_t> entry()
{
    auto pending = greet("PACE"); // 此时定时器还未启动。
    const auto text = co_await std::move(pending);
    co_return text.size();
}

int main()
{
    return pace::run(entry) == 11 ? 0 : 1;
}
```

## 类型

### `task<T>` 与 `task<void>`

```cpp
template <class T = void>
class [[nodiscard]] task;
template <>
class [[nodiscard]] task<void>;
```

两种形式都提供下列成员。对于有返回值的任务，`co_return` 在协程帧中构造 `T`，`co_await` 将其移出。
`task<void>` 可以用 `co_return;` 结束，也可以直接执行到协程体末尾。

```cpp
struct promise_type;
struct [[nodiscard]] awaiter;
using handle_type = std::coroutine_handle<promise_type>;

task() noexcept = default;
task(task&& other) noexcept;
task& operator=(task&& other) noexcept;
task(const task&) = delete;
task& operator=(const task&) = delete;
~task();
[[nodiscard]] handle_type release() noexcept;
awaiter operator co_await() && noexcept;
```

| 成员 | 行为 |
|:--|:--|
| `task()` | 创建空任务，没有协程帧。 |
| 移动构造 | 接管协程帧，源对象变为空。 |
| 移动赋值 | 销毁目标对象原有的协程帧，再接管源对象的协程帧。自赋值不产生影响。 |
| `~task()` | 销毁仍持有的协程帧。不会启动协程体，也不会等待任务完成。 |
| `release()` | 返回原始句柄并清空任务。句柄可能为空。对于非空句柄，调用方负责将协程运行到结束，并将协程帧恰好销毁一次。该调用不会调度任务。 |
| `operator co_await() &&` | 将协程帧移交给等待器。临时任务可以直接等待，具名任务要写 `co_await std::move(work)`。 |

任务不支持对左值使用 `co_await`，也不提供 `get()`、`result()`、`done()` 或到 `bool` 的转换。

### `task<T>::awaiter`

等待器为一次 `co_await` 持有子任务的协程帧。应用代码只通过等待表达式使用它。

1. 如果操作边界没有单独绑定令牌，子任务就继承父任务的取消令牌。如果令牌已经取消，协程体不会启动。
2. 等待子任务的协程成为它完成后要恢复的父协程（continuation）。控制权直接转给子任务。
3. 子任务到达最终挂起点时，控制权交还父协程。等待器先重新抛出已保存的异常。没有异常时，
   它会在交付返回值或结束对 `void` 任务的等待之前检查取消状态。
4. 包含 `co_await` 的完整表达式结束时，临时等待器销毁子任务的协程帧。

等待空任务会立即失败。[结果任务](#结果任务)通过返回值报告取消和部分错误。

### `promise_type`

编译器在协程帧内创建 `promise_type` 对象。协程在初始挂起点暂停，因此任务可以惰性启动。
promise 记录执行结果，在最终挂起后仍然存活，直到所有者销毁协程帧。它的成员和布局属于实现细节。

交给 [`io_context::spawn`](io-context.zh.md#io_context) 的根任务没有等待它的父协程。
它在最终挂起时通知所属上下文。上下文在调度后处理已完成的根任务，检查异常并销毁相应的协程帧。
上下文自身销毁时也会销毁仍然持有的根任务。

[`pace::run`](run.zh.md) 和 [`task_group::spawn`](structured-concurrency.zh.md#task_group) 都通过一个
`task<void>` 根任务等待传入的任务，记录其执行结果。这样，用户任务可以把值交给 `run` 或子任务的等待句柄。

### 结果任务

`task<result<U>>` 用 [`result<U>`](../errors.zh.md#以结果值返回错误) 表示成功和下表列出的失败。
如果协程体启动前或最后一次检查时令牌已取消，等待表达式返回 `result<U>::failure(token.error())`。
这次检查优先于已经保存的值，包括表示失败的值。下表以外的异常仍会向调用方传播。

| 从协程体抛出的异常 | 结果中的错误 |
|:--|:--|
| `std::system_error` | 保留原错误码及其类别 |
| `std::bad_alloc` | `std::errc::not_enough_memory` |
| `std::length_error` | `std::errc::message_size` |
| `std::invalid_argument` | `std::errc::invalid_argument` |
| 其他 `std::runtime_error` | `std::errc::io_error` |

## 函数

### `pace::as_result`

```cpp
// pace::as_result_t 的成员
template <class T>
task<result<T>> operator()(task<T> operation) const;
```

使用 `co_await pace::as_result(std::move(work))` 消费已有的 `task<T>` 并取得 `result<T>`。
`task<void>` 也可以这样适配。适配器本身是惰性的。实参求值和任务创建仍可能在任务可供等待之前抛出异常。

### `this_task::cancellation`

```cpp
namespace pace::this_task
{
detail::cancellation_awaiter cancellation() noexcept;
}
```

`co_await pace::this_task::cancellation()` 返回当前任务的 `cancellation_token` 副本，
即使正在取消也不会挂起或抛出异常。可以在清理时检查 `cancelled()`，或把令牌传给自定义等待操作。
如果协程的 promise 没有 PACE 令牌，返回空令牌。等待器类型不透明。

使用 [`with_cancellation` 或 `shield`](structured-concurrency.zh.md) 改变操作响应取消的方式。
运行时负责绑定令牌和处理任务组的完成过程。

## 错误

| 情形 | 结果 |
|:--|:--|
| 等待空任务或已经移走的任务 | 抛出 `std::logic_error`，结果任务也一样。 |
| 子任务抛出未捕获的异常 | `co_await` 重新抛出该异常，[结果任务](#结果任务)会把其中一部分转换为错误码。 |
| 子任务的令牌已取消 | 抛出 `std::system_error` 或返回失败结果。取消的错误码是 `std::errc::operation_canceled`，截止时间到期则为 `std::errc::timed_out`。 |

根任务抛出未捕获的异常通常会使上下文停止。[`io_context::run`](io-context.zh.md#错误) 在排空待处理工作后
重新抛出记录的第一个错误。关闭过程中，上下文会忽略根任务抛出的 `operation_canceled`。
[`pace::run`](run.zh.md) 仍会向调用方报告入口任务被取消。

## 线程与并发

任务没有自己的执行器。等待任务不会切换线程，也不保证经过一次调度。
子任务如果没有挂起就完成，会直接把控制权交还父任务。绑定到某个 `io_context` 的操作必须在该上下文中运行。

等待任务即消费它。要并发运行多个独立任务，可以使用[任务组](structured-concurrency.zh.md#task_group)。

## 生命周期与所有权

- 协程帧持有按值传入的参数，直到协程帧销毁。
- 引用、指针、`std::span` 和 `std::string_view` 借用它们指向的对象。
  在任务使用这些对象期间，请保持对象存活，尤其是跨越挂起点时。
- 协程 lambda 的捕获保存在闭包对象中。调用临时的捕获 lambda 并保存返回的任务，可能让任务引用已经销毁的闭包。
  应把 lambda 本身交给 `pace::run`、`with_options` 或 `task_group::spawn`，或使用按值传参的具名协程函数。
- 可以安全地丢弃尚未启动的任务。如果任务已挂起并注册了等待操作，请请求取消，让它自行结束。

运行中的上下文可以复用小型协程帧的存储空间。帧缓存与符合条件的分配器节点共享预算，
具体上限由[资源档位](io-context.zh.md#资源档位)决定。`run()` 退出时，运行线程释放缓存。
较大的帧和需要扩展对齐的帧绕过缓存。启用 sanitizer 时禁用缓存。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| 默认 `T` | `void` |
| 每个任务的消费者 | 1 |
| 非 `void` 返回值 | `std::optional<T>` 接受且能从 `T&&` 隐式构造的对象类型。不支持引用。 |
| 可缓存的最大协程帧 | 4 KiB |
| 每个反应器的帧缓存预算 | `low_memory` 档为 32 KiB，其余档位为 128 KiB |

## 参见

- [`io_context`](io-context.zh.md) 介绍根任务、定时器与就绪等待
- [`pace::run`](run.zh.md) 介绍如何在 `main` 中运行一个任务直至结束
- [结构化并发](structured-concurrency.zh.md) 介绍令牌、截止时间与任务组
- [任务与定时器教程](../../tutorial/04-tasks-and-timers.zh.md)
- [所有权](../../explanation/ownership.zh.md)
