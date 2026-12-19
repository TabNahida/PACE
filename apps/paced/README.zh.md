<!-- source-hash: a85f142494de -->
# paced 配置与运行

[English](README.md) · [示例配置](pace.toml) · [网关行为](../../docs/reference/gateway/README.zh.md)

`paced` 是使用 TOML 配置的前台 HTTP 服务器。构建默认关闭。启用时仅程序依赖 toml++ 3.4.0，PACE 库仍使用原有的 C++20 构建。请在仓库根目录运行以下命令。

```sh
xmake f -m release --paced=y --http1=y -y
xmake build paced
xmake run -w . paced check -c apps/paced/pace.toml
xmake run -w . paced run -c apps/paced/pace.toml
```

示例在 `127.0.0.1:8080` 监听。先在本机 9001、9002 端口启动两个 HTTP 源站，在另一个终端请求 `curl -H 'Host: localhost' 'http://127.0.0.1:8080/api/items?q=1'`。重复请求时，两个源站轮流收到 `/api/items?q=1`。没有源站时可将示例中的整个 `[[site.proxy]]` 段替换为下方的静态目录配置，在配置旁建立 `public/index.html`，然后请求 `/`。

```toml
[[site.files]]
prefix = "/"
directory = "public"
```

## 配置规则

- 顶层 `listen` 必填，支持单个数字地址和端口，如 `127.0.0.1:8080` 或 `[::1]:8080`。端口范围为 1–65535。通配地址可能同时开放 IPv4 和 IPv6。可选 `workers` 默认 1，范围 1–256。HTTP/1 的 `max_requests_per_connection` 默认 1000，范围 1–10000000。
- 每个 `[[site]]` 都需要非空的 `hosts` 字符串数组和至少一个路由。支持精确主机名、IP 和 `*.example.com`。主机名不写端口。未匹配时使用空的默认站点，普通请求返回 404。TLS 证书不覆盖请求主机时可能先返回 421。
- `[[site.proxy]]` 需要 `prefix` 和非空的 `upstreams` URL 数组。按完整路径段匹配，最长前缀优先。`strip_prefix` 默认 false，`balance` 默认 `round_robin`，可选 `least_connections`。每个 worker 对每个上游的 `max_connections` 默认 64，范围 1–1000000。空闲池上限为 16 与该值中的较小值。`timeout_ms` 默认 30000，范围 1–86400000，限制缓冲交换或流式响应头。响应缓存关闭。
- `[[site.files]]` 需要 `prefix` 和 `directory`。只挂载可公开的小文件目录。程序同步读取文件，默认单文件上限 8 MiB。所有相对路径以配置文件目录为基准。
- 源站使用主机名时启用 `--dns=y`。HTTPS 需要 `--tls=y`，HTTP/2 需要 `--http2=y`。要启用 HTTPS 监听，在首个站点前添加 `[tls]`，设置 `certificate` 和 `key` 为 PEM 证书链和未加密私钥路径。可在各站点用 `[site.tls]` 覆盖这两个字段。未设置顶层 TLS 时监听明文 HTTP。

## 校验和停机

`check` 检查配置、静态目录、证书和编译特性，不绑定端口，不探测上游。未知字段、重复站点和无效配置会导致非零退出。端口冲突在 `run` 时报告。在 POSIX 系统上，SIGHUP 只重载证书，失败时保留原证书。修改 TOML 后需重启。SIGTERM 或 Ctrl+C 触发优雅停止，默认等待在途请求最多 30 秒。

运行 `python3 tests/gateway/paced.py /path/to/paced` 验证最小构建。启用 TLS 的构建需追加 `--tls`，使用链接 OpenSSL 的 Python。macOS 自带 LibreSSL 2.8.3 在本机未通过 PACE 的 TLS 1.2 EMS 和安全重协商检查。
