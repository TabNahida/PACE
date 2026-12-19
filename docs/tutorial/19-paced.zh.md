<!-- source-hash: 203237cb499e -->
# 19. 用 paced 运行网关

[English](19-paced.md) · [学习路径](README.zh.md) · [资源档位](18-resource-profiles.zh.md)

本章用一份 TOML 配置提供静态目录、转发 API 请求并查看结果。在 PACE 1.3.0 源码根目录运行命令。
所有监听器都只绑定回环地址。已有独立程序时跳过前两条构建命令，把 `xmake run -w . paced` 换成程序路径。

```sh
xmake f -c -m release --paced=y --http1=y --tls=n --tests=n -y
xmake build paced
mkdir -p build/lesson19/public
printf 'hello from paced\n' > build/lesson19/public/index.html
```

将以下内容保存为 `build/lesson19/pace.toml`。监听设置写在第一个表之前。路径以配置文件的目录为基准。
将访问日志保存在公开目录之外。

```toml
listen = "127.0.0.1:8080"
workers = 1
drain_timeout_ms = 5000

[observability]
listen = "127.0.0.1:9090"
access_log = "access.jsonl"

[[site]]
hosts = ["localhost"]

[[site.files]]
prefix = "/"
directory = "public"

[[site.proxy]]
prefix = "/api"
strip_prefix = true
upstreams = ["http://127.0.0.1:9001"]
```

## 先检查再监听

在第一个终端执行以下命令。`check` 验证路径和配置，不占用端口。端口冲突仍可导致 `run` 失败。
可以先故意拼错 `workers` 再执行一次 `check`，观察提示，改正后再启动服务器。

```sh
xmake run -w . paced check -c build/lesson19/pace.toml
xmake run -w . paced run -c build/lesson19/pace.toml
```

在第二个终端进入同一源码目录，启动本机源站。

```sh
python3 -m http.server 9001 --bind 127.0.0.1 --directory build/lesson19/public
```

## 验证两条路径

使用第三个终端。前两个请求都应返回 `hello from paced`，但只有第二个请求会到达 Python。
更长的 `/api` 路由命中并去除了前缀，所以 Python 日志中应显示 `/index.html?q=1`。
第三个请求没有匹配的站点，返回 404。健康检查输出 `ok`。

```sh
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/
curl -fsS -H 'Host: localhost' 'http://127.0.0.1:8080/api/index.html?q=1'
curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: other.invalid' http://127.0.0.1:8080/
curl -fsS http://127.0.0.1:9090/healthz
curl -fsS http://127.0.0.1:9090/metrics | grep '^paced_' | head
```

按 Ctrl-C 停止 Python，重复前两个请求。静态路径仍然可用，代理请求失败，管理端点仍然报告进程正在服务。
管理端点没有身份认证，应保持绑定回环地址。它的健康检查不探测上游。

按 Ctrl-C 停止 `paced`，查看 `build/lesson19/access.jsonl`。访问日志异步写入，停机后再检查写完的文件。
增加 `workers` 前先按每个 worker 的上游连接池计算资源预算。HTTPS、HTTP/2、HTTP/3、证书重载及服务安装
见[配置手册](../../apps/paced/README.zh.md)。

下一章介绍[点对点连接与浏览器通信](20-peers.zh.md)。
