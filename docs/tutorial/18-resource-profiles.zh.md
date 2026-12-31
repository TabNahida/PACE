<!-- source-hash: e978ce704665 -->
# 18. 选择资源档位

[English](18-resource-profiles.md) · [学习路线](README.zh.md) · [WebTransport](17-webtransport.zh.md)

并发 DNS 查询会消耗大量 CPU 时间处理套接字调用。HTTP/2 服务则可能在传输结束很久后仍占用大缓冲。PACE 1.2 允许它们各自选择合适的策略，业务处理代码可以沿用。已有项目默认仍使用 `throughput`。

## 设置项目默认值

将第 1 章的包依赖替换为以下两行。仓库收录 1.4.0 后即可固定该版本。第 19 和 20 章可以直接使用本版源码。

```lua
add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")
add_requires("pace 1.4.0", {configs = {resource_profile = "low-cpu"}})
```

源码构建时执行 `xmake f -m release --resource_profile=low-cpu -y` 并重新编译。`pace::run` 使用编译时默认值，可通过 `pace::default_resource_profile()` 查看。

## 覆盖一个上下文

将 `main.cpp` 替换为下面的程序。I/O 后端仍由系统自动选择。

<!-- program: examples/tutorials/18_profiles.cpp -->
```cpp
#include <pace/runtime/io_context.hpp>

#include <iostream>

int main()
{
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::balanced);
    io.post(
        [&]
        {
            std::cout << pace::to_string(io.profile()) << '\n';
            io.stop();
        }
    );
    io.run();
}
```

执行 `xmake f -c -m release -y` 和 `xmake run hello`，输出为 `balanced`。删除构造函数的第二个参数再运行，输出变为 `low-cpu`。在开启示例的 PACE 源码目录也可运行 `xmake run chapter18_profiles`。

## 按负载选择

- **吞吐档**保留更大的缓存和接收批次。请先对照持续传输时每秒完成的请求数。
- **均衡档**保留 128 KiB 帧缓存，同时共享 HTTP/2 读取缓冲并归还已消费的 TLS 记录，适合混合负载。
- **低内存档**回收 HTTP/2 和 WebSocket 的空闲大缓冲，缩小 QUIC 和 HTTP/3 池，每个反应器只缓存 32 KiB 协程帧。突发任务可能消耗更多 CPU。
- **低 CPU 档**批量收发已排队的 DNS 请求，减少多余唤醒。在就绪后端上，立即写完的 HTTP/1 短响应可省去发送计时器操作。

验证回收效果时，在同一进程上保持连接，先后施加两次突发流量。记录首次突发前、峰值时和停止流量数个检查周期后的内存。
比较两次突发第一秒的 P99 和每条连接的完成量。worker 释放备用缓冲后，分配器仍可能保留部分页面。

在[性能矩阵](../performance/resource-profiles.zh.md)中对照同样大小的请求。先用 P99 筛选符合延迟目标的档位，再比较每次操作的 CPU 时间和突发后的内存。另见[各项预算](../reference/runtime/io-context.zh.md#资源档位)和[实用指南](../guides/README.zh.md)。

下一章介绍[在具名站点运行网关](19-gateway.zh.md)。
