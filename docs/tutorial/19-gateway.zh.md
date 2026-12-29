<!-- source-hash: 8b3c60c999a0 -->
# 19. 在具名站点运行网关

[English](19-gateway.md) · [学习路径](README.zh.md) · [资源档位](18-resource-profiles.zh.md)

在同一个监听端口上，`localhost` 站点可以托管静态文件、代理 API 并提供自身健康检查。本章将验证哪些请求会到达源站、源站停止后哪些路径仍能访问，以及如何统计接入的连接数。

## 配置站点

沿用[第 1 章](01-install-and-first-program.zh.md)的 `hello` 工程及默认开启的 HTTP/1.1，用下面的程序替换 `main.cpp`。

<!-- program: examples/tutorials/19_gateway.cpp -->
```cpp
#include <pace/http/app.hpp>

#include <iostream>
#include <memory>

int main()
{
    pace::http::app app;
    auto counters = std::make_shared<pace::gateway::observer>();
    app.observe(counters);
    auto& site = app.site({"localhost"});
    site.get("/healthz", [] { return pace::http::text("ok\n"); });
    site.mount("/files", "public");
    site.proxy("/api", "http://127.0.0.1:9001");
    app.listen({"127.0.0.1", 8080});
    app.run();
    std::cout << "Accepted connections: " << counters->connections.accepted.load() << '\n';
}
```

在工程目录中创建两个内容不同的页面。启动网关时指定 `-w .`，让程序能找到 `public` 目录。[挂载和代理规则](14-gateway.zh.md)仅适用于该具名站点。网关和源站都只监听回环地址。

```sh
mkdir -p public origin
printf 'static page\n' > public/index.html
printf 'origin page\n' > origin/index.html
xmake f -c -m release -y
xmake build hello
xmake run -w . hello
```

在第二个终端中进入同一目录，启动 Python 源站。

```sh
python3 -m http.server 9001 --bind 127.0.0.1 --directory origin
```

## 验证路由

在第三个终端中依次发出四个请求。

```sh
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/files/index.html
curl -fsS -H 'Host: localhost' 'http://127.0.0.1:8080/api/index.html?q=1'
curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: other.invalid' http://127.0.0.1:8080/files/index.html
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/healthz
```

依次应看到 `static page`、`origin page`、`404` 和 `ok`。Python 只会记录 `/index.html?q=1`。反向代理默认去掉 `/api` 前缀，保留查询串。未匹配的主机名会落到没有配置路由的默认站点。

用 Ctrl-C 停止 Python，再次发出请求。代理请求会失败，静态文件和 `/healthz` 仍可访问。这里的健康检查仅检测网关本身。
用 Ctrl-C 停止网关，查看[观测器](../reference/gateway/README.zh.md)统计的接入连接数。一次连接可以处理多个请求。

## 从 paced 迁移

当前开发版移除了 `paced` 可执行程序和它引入的 toml++ 依赖。请按
[1.5 迁移指南](../migration/1.4-to-1.5.zh.md#迁移-paced-部署)更新构建脚本。
C++ 网关接口继续由 PACE 提供。上面的示例用代码定义路由，不加载 TOML，也不包含原有的独立管理端口和访问日志。

现有部署请保留相互匹配的二进制和配置文件。切换前参阅 [v1.4.1 版手册与服务文件](https://github.com/TabNahida/PACE/tree/v1.4.1/apps/paced)，关注 [PACEND 的接手进展](https://github.com/TabNahida/PACEND/issues/1)。替换服务前，请先确认配置兼容性，并验证路由、日志和停机行为。

下一章介绍[点对点连接与浏览器通信](20-peers.zh.md)。
