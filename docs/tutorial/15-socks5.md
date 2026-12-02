# Use and run a SOCKS5 proxy

[简体中文](15-socks5.zh.md) · [Tutorial](README.md)

Enable the proxy and HTTP/1 package configs for this example.

```lua
add_requires("pace", {configs = {proxy = true, http1 = true}})
target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

## Start a local listener

This server accepts connections on loopback and permits CONNECT only to a local HTTP service on port 8080.
The access callback sees the authenticated username when an authentication policy is supplied.

```cpp
#include <pace/proxy.hpp>

int main()
{
    pace::run([](pace::io_context& io) -> pace::task<void>
    {
        auto listener = pace::tcp::listen(io, {"127.0.0.1", 1080});
        pace::proxy::server_options options;
        options.authorize = [](const pace::proxy::access_request& req)
        {
            return pace::proxy::access_decision{
                .allow = req.cmd == pace::proxy::command::connect
                      && req.target == pace::proxy::address{"127.0.0.1", 8080}
            };
        };
        co_await pace::proxy::serve(listener, std::move(options));
    });
}
```

## Fetch through the proxy

Run an HTTP service on loopback port 8080. In a second program, pass a chain to the HTTP client. A second URL
in the chain would select another proxy reached through the first.

```cpp
#include <pace/http1.hpp>

int main()
{
    pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
    auto response = pace::http::get("http://127.0.0.1:8080/", {}, {}, {.proxy = &route});
    return response.status == 200 ? 0 : 1;
}
```

For a hostname, choose `socks5h://` to resolve it at the proxy or `socks5://` to resolve it on the client.
The server above restricts the target to a numeric loopback address. To receive a stream for another protocol,
use `co_await pace::tcp::connect(host, port, {.proxy = route})` in a coroutine. For BIND, UDP and Kerberos,
see the [proxy reference](../reference/proxy/README.md).
