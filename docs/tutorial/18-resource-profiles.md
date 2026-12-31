# 18. Choose a resource profile

[中文](18-resource-profiles.zh.md) · [Learning path](README.md) · [WebTransport](17-webtransport.md)

A DNS resolver with many queued queries spends CPU on socket calls. A server with many idle HTTP/2 connections can retain buffers long after a transfer. PACE 1.2 lets these processes choose different policies without changing their handlers. Existing programs keep `throughput` by default.

## Set a project default

Replace the package requirement in chapter 1 with the following lines. Use the pin once the chosen repository lists 1.4.0. Chapters 19 and 20 can run directly from this checkout.

```lua
add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")
add_requires("pace 1.4.0", {configs = {resource_profile = "low-cpu"}})
```

For a source checkout, run `xmake f -m release --resource_profile=low-cpu -y` and rebuild. `pace::run` uses the compiled default. Inspect it with `pace::default_resource_profile()`.

## Override one context

Replace `main.cpp` with this program. The backend remains automatic.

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

Run `xmake f -c -m release -y` and `xmake run hello`. The program prints `balanced`. Remove the second constructor argument and try again to see `low-cpu`. In a PACE checkout with examples enabled, run `xmake run chapter18_profiles`.

## Select by workload

- **Throughput** keeps larger caches and receive batches. Compare sustained rates before choosing it.
- **Balanced** keeps the 128 KiB frame cache while sharing HTTP/2 scratch and returning consumed TLS input. Try it for mixed services.
- **Low memory** trims idle HTTP/2 and WebSocket storage, reduces QUIC and HTTP/3 pools and keeps only 32 KiB of cached frames per reactor. Task bursts may cost more CPU.
- **Low CPU** batches pending DNS requests and reads, avoids unnecessary wakeups and skips timer setup for short HTTP/1 responses that complete immediately on readiness backends.

To check reclamation, keep the connections open between two bursts in the same process. Record
memory before the first burst, at peak, and after several worker inspection intervals with no traffic.
Compare the first second of the second burst with the first, including p99 and per-connection progress.
An allocator may retain pages after the worker has freed its spare buffers.

Compare the [matrix](../performance/resource-profiles.md) at equal request sizes. Check p99 against your latency target, then compare CPU per completion and memory after the burst. See [the full budgets](../reference/runtime/io-context.md#resource-profiles) and [practical guides](../guides/README.md).

Next, [run a gateway on a named site](19-gateway.md).
