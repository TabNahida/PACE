<!-- source-hash: af2f219b4d90 -->
# 同步

[English](sync.md) · [运行时](README.zh.md)

## 概述

一个 context 上的 task 之间的协程同步：`async_mutex` 是 task 可以跨越挂起持有的 FIFO 互斥锁，`async_event` 是供一个
等待 task 使用的自动复位事件。两者都挂起等待的协程而不是阻塞线程，通过 context 的就绪队列恢复它、从不内联恢复，
并遵循运行时的取消规则：等待者以其 token 的错误结束，context 停止后则以 `operation_canceled` 结束。

| 头文件 | 包 config |
|:--|:--|
| `<pace/runtime/sync.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含 |

它们用于一个 context 拥有的状态，例如多路复用的连接：许多 task 向同一个传输写帧，而每一帧都必须完整地发出；或者
一个流的读者等待连接的帧读取器交付数据。两者都不是线程安全的；在 context 之间请使用
[`channel`](cross-context.zh.md#channel)。

| 需求 | 使用 |
|:--|:--|
| task 跨越多个 `co_await` 轮流使用一个资源（共享传输上同一时间只有一个写者） | `async_mutex` |
| 一个 task 等待另一个 task 通知它再检查一次（数据到达、腾出了空间） | `async_event` |
| 值从生产者传给一个消费者，生产者可能在其他线程上 | [`channel<T>`](cross-context.zh.md#channel) |

## 概要

```cpp
#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>
#include <string>

using namespace std::chrono_literals;

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::async_mutex mutex(io);
            pace::async_event done(io);
            std::string order;
            int left = 3;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (const char name : {'a', 'b', 'c'})
                    {
                        (void)group.spawn(
                            [&, name]() -> pace::task<void>
                            {
                                auto held = co_await mutex.scoped_lock(); // 按到达顺序轮流
                                order += name;
                                co_await pace::sleep_for(1ms); // 挂起期间仍然持有
                                order += name;
                                if (--left == 0)
                                {
                                    done.set();
                                }
                            }
                        );
                    }
                    co_await done.wait(); // 若 set() 先发生，它会被记住
                }
            );
            std::cout << order << '\n'; // aabbcc
        }
    );
}
```

## 类型

### `async_mutex`

```cpp
class async_mutex
{
public:
    class guard;
    class lock_awaiter;        // co_await: void, with the mutex held
    class scoped_lock_awaiter; // co_await: guard

    explicit async_mutex(io_context& owner) noexcept;
    ~async_mutex();
    async_mutex(const async_mutex&) = delete;
    async_mutex& operator=(const async_mutex&) = delete;

    [[nodiscard]] lock_awaiter lock() noexcept;
    [[nodiscard]] scoped_lock_awaiter scoped_lock() noexcept;
    [[nodiscard]] bool try_lock() noexcept;
    void unlock() noexcept;
};
```

`owner` 上的协程使用的互斥锁。task 可以跨越任意多次挂起持有它；其他想要它的 task 在队列中等待，顺序就是它们调用
`co_await lock()` 的顺序。awaiter 是不透明的 `[[nodiscard]]` 类型：要立即 await 返回的对象。

| 成员 | 行为 |
|:--|:--|
| `async_mutex(owner)` | 一个未加锁的互斥锁。不分配内存。 |
| `co_await lock()` | 完成时已持有互斥锁。空闲的互斥锁会立即取得，不挂起。否则 task 排到队尾，在互斥锁交给它之后恢复。在不运行 `owner` 的线程上抛出 `std::logic_error`；`owner` 停止后抛出 `operation_canceled`（互斥锁空闲也一样）；对于需要等待的 task，若它先被取消，则抛出 task token 的错误。 |
| `co_await scoped_lock()` | 同 `lock()`，返回一个负责解锁的 `guard`。 |
| `try_lock()` | 若无人持有则取得互斥锁，返回是否取得。从不等待，也从不插队：只要有等待者在排队或已被交予互斥锁，它就返回 `false`。 |
| `unlock()` | 把互斥锁交给最早的等待者；无人等待时释放它。从此刻起由该等待者持有互斥锁，它的恢复排入 `owner` 的队列：在之后的轮次运行，绝不在 `unlock()` 内部运行。对未持有的互斥锁调用 `unlock()` 是未定义行为；调试构建会断言。 |
| `~async_mutex()` | 以 `operation_canceled` 恢复每个等待者，包括刚被交予互斥锁的那个，它随后不会再访问已销毁的互斥锁。销毁一个正被运行中的 task 持有的互斥锁是未定义行为：之后的解锁会使用已销毁的对象。 |

**取消。** token 被取消的等待者离开队列，它的 `co_await` 抛出 token 的错误（`operation_canceled`，截止时间则为
`timed_out`）；互斥锁和其他等待者不受影响。已被交予互斥锁、但在恢复之前被取消的等待者会把互斥锁传给下一个等待者
然后抛出，所以取消绝不会让互斥锁留在一个已经放弃的 task 手里。`owner` 停止时，每个等待者都以 `operation_canceled`
恢复。token 已被取消的 task 仍会取得空闲的互斥锁，就像其他无需挂起即可完成的操作一样；只有等待才会观察 token。

### `async_mutex::guard`

```cpp
class [[nodiscard]] async_mutex::guard
{
public:
    guard() noexcept;
    guard(async_mutex& mutex, std::adopt_lock_t) noexcept;
    guard(guard&& other) noexcept;
    guard& operator=(guard&& other) noexcept;
    ~guard();

    void unlock() noexcept;
    [[nodiscard]] bool owns_lock() const noexcept;
};
```

拥有 `async_mutex` 的一次加锁，销毁时解锁，异常展开时也是如此。只能移动。默认构造或被移走的 guard 不拥有任何锁；
`guard(mutex, std::adopt_lock)` 接管由 `try_lock()` 或 `lock()` 取得的锁。移动赋值会先解锁 guard 原先拥有的互斥锁。
`unlock()` 提前释放，对空 guard 不做任何事；`owns_lock()` 表示它是否仍持有锁。

### `async_event`

```cpp
class async_event
{
public:
    class wait_awaiter; // co_await: void

    explicit async_event(io_context& owner) noexcept;
    ~async_event();
    async_event(const async_event&) = delete;
    async_event& operator=(const async_event&) = delete;

    [[nodiscard]] wait_awaiter wait() noexcept;
    void set() noexcept;
};
```

`owner` 上供一个等待协程使用的自动复位事件：一个由 `set()` 置起、由完成的 `wait()` 清除的标志。它适合每次被唤醒后
重新检查条件的单个消费者（`while (!ready()) co_await event.wait();`），因此陈旧的信号只多花一次检查，而且不会错过
信号。

| 成员 | 行为 |
|:--|:--|
| `async_event(owner)` | 一个未置位的事件。不分配内存。 |
| `co_await wait()` | 若事件已置位，立即完成（不挂起）并清除它。否则挂起直到 `set()`。在不运行 `owner` 的线程上或已有另一个 `wait()` 挂起（已被 `set()` 唤醒但尚未运行的也算）时抛出 `std::logic_error`；`owner` 停止后抛出 `operation_canceled`（事件已置位也一样）；对于需要等待的 task，若它先被取消，则抛出 task token 的错误。 |
| `set()` | 唤醒挂起的 `wait()`，其恢复排入 `owner` 的队列，绝不在 `set()` 内部运行；或者为下一次 `wait()` 置位事件。对已置位的事件再次置位不改变任何东西：等待之前的两次置位只算一个信号。 |
| `~async_event()` | 以 `operation_canceled` 恢复挂起的等待者，包括已被 `set()` 唤醒但尚未运行的那个。 |

**取消。** 被取消的等待抛出 token 的错误，事件保持原样。已被 `set()` 唤醒、但在恢复之前被取消的等待会抛出并重新
置位事件，于是信号交给下一次 `wait()`，而不会丢失。`owner` 停止时，挂起的等待以 `operation_canceled` 恢复。

## 示例：许多 task 在一个流上写帧

多路复用协议（smux、yamux、HTTP/2 式的分帧）把每一帧写成一个头部和一个载荷。两次 `write_all` 就是两次挂起，
另一个 task 的帧不能落在它们之间。这里的流可以是 `tcp::stream`、`tls::stream`，或任何带有
`write_all(std::span<const std::byte>)` 和 `context()` 的类型；运行这段代码的测试使用每轮只接受一个字节的流，并检查
每一帧都完整到达。

<!-- snippet: sync-frame-writer -->
```cpp
// Many tasks send frames over one stream. A frame is a header and a payload written separately; the mutex keeps
// another task's frame from landing between them while a write_all is suspended.
template <class Stream>
class frame_writer
{
public:
    explicit frame_writer(Stream& stream)
        : stream_(stream)
        , sending_(stream.context())
    {
    }

    pace::task<void> send(std::uint8_t channel, std::span<const std::byte> payload)
    {
        if (payload.size() > 0xffff)
        {
            throw std::length_error("frame payload too long");
        }
        const std::array header{
            static_cast<std::byte>(channel),
            static_cast<std::byte>(payload.size() >> 8),
            static_cast<std::byte>(payload.size() & 0xff),
        };
        auto held = co_await sending_.scoped_lock(); // senders take turns in the order they arrive
        co_await stream_.write_all(header);
        co_await stream_.write_all(payload);
    }

private:
    Stream& stream_;
    pace::async_mutex sending_;
};
```

## 错误

| 错误 | 时机 |
|:--|:--|
| `std::logic_error` | 在不运行 owner 的线程上 await `lock()`、`scoped_lock()` 或 `wait()`；已有一个 `wait()` 挂起、或已被唤醒但尚未运行时再次 `wait()` |
| `std::system_error`，`operation_canceled` | owner 已停止（进行中的等待，或之后开始的等待）；等待中的 task 的 token 被取消；task 等待期间互斥锁或事件被销毁 |
| `std::system_error`，`timed_out` | 等待中的 task 的截止时间已过 |

`try_lock()`、`unlock()` 和 `set()` 不抛出异常。与 `io_context::cancel` 一样，如果 context 的就绪队列无法增长以排入
等待者的恢复，它们会调用 `std::terminate`。

## 线程与并发

| 调用 | 调用方 |
|:--|:--|
| 构造函数 | 任意线程 |
| `co_await lock()`、`co_await scoped_lock()`、`co_await wait()` | owner 线程上的协程 |
| `try_lock()`、`unlock()`、`set()`、`guard` 的成员、析构函数 | owner 的线程；或在没有线程运行 owner 时的任意线程 |

两种类型都不是线程安全的：它们没有内部锁，正确性来自 owner 的单一线程。在 owner 运行期间从另一个线程调用是未定义
行为：其后果之一是本应唤醒的等待者的恢复被丢弃，该 task 再也不会运行。调试构建会断言非等待成员运行在 owner 的线程上，
或运行在没有线程运行 owner 的时候。要从另一个线程唤醒 task，请通过 [`channel`](cross-context.zh.md#channel) 给它发送一个值，
或向 owner [`post`](io-context.zh.md) 一个调用 `set()` 的回调。

## 生命周期与所有权

- **等待者位于它们自己的帧中。** 队列链接的是等待协程帧中的 awaiter；队列本身不分配内存。token 可被取消的 task
  （每个 `task_group` 子任务、每个带截止时间的 task）在等待期间向 owner 的 `on_cancel` 注册，与每个运行时等待相同，
  这次注册会分配内存；它也传递 owner 的停止。对于没有这种 token 的等待者，互斥锁或事件在第一次有这样的等待者时注册
  一次，并保留这个用于 owner 停止的注册，直到自身被销毁。
- **对象要比它的使用者活得久。** 持有互斥锁的 task 或 guard 不能比互斥锁活得更久。销毁有等待者的互斥锁或事件是允许
  的：等待者以 `operation_canceled` 恢复。
- **被销毁的 context 带走它的等待者。** 在等待中被销毁的帧（它的 context 被拆除而没有恢复它）会离开队列；已被交予
  互斥锁的帧会把互斥锁传下去，已被 `set()` 唤醒的帧会重新置位事件。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| 每个 `async_mutex` 的等待者 | 无上限，先进先出 |
| 每个 `async_event` 的等待者 | 1 |
| `async_event` 记住的信号数 | 1（自动复位） |
| 公平性 | 严格 FIFO；`unlock()` 直接移交，因此之后的 `lock()` 或 `try_lock()` 都不会越过等待者 |

## 参见

- [结构化并发](structured-concurrency.zh.md)：会取消等待者的 token、截止时间和任务组
- [跨 context 通信](cross-context.zh.md)：`channel`，用于线程之间的值和唤醒
- [`io_context`](io-context.zh.md)：就绪队列和 `stop()`
