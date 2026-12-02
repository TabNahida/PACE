<!-- source-hash: a0a9aa3b70e6 -->
# 使用和运行 SOCKS5 代理

[English](15-socks5.md) · [教程](README.zh.md)

本例在包配置中启用代理和 HTTP/1。

```lua
add_requires("pace", {configs = {proxy = true, http1 = true}})
target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

## 启动本地监听器

服务端监听环回地址，只允许 CONNECT 到本机 8080 端口上的 HTTP 服务。传入认证策略后，
访问控制回调可以读取已认证的用户名。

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

## 通过代理访问服务

在环回地址的 8080 端口运行一个 HTTP 服务。在第二个程序中将代理链传给 HTTP 客户端。
如果在链中添加第二个 URL，客户端会通过第一跳访问第二个代理。

```cpp
#include <pace/http1.hpp>

int main()
{
    pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
    auto response = pace::http::get("http://127.0.0.1:8080/", {}, {}, {.proxy = &route});
    return response.status == 200 ? 0 : 1;
}
```

对于主机名，使用 `socks5h://` 可让代理解析，使用 `socks5://` 则在客户端解析。
上面的服务端只允许数字形式的环回地址。若要在其他协议中使用字节流，可在协程中调用
`co_await pace::tcp::connect(host, port, {.proxy = route})`。BIND、UDP 与 Kerberos 的用法见[代理参考](../reference/proxy/README.zh.md)。
