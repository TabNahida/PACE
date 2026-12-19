<!-- source-hash: c5e8cdcffbbb -->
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
- `[[site.proxy]]` 需要 `prefix` 和非空的 `upstreams` URL 数组。按完整路径段匹配，最长前缀优先。`strip_prefix` 默认 false，`balance` 默认 `round_robin`，可选 `least_connections`。每个 worker 对每个上游的 `max_connections` 默认 64，范围 1–1000000。空闲池上限默认为 16 与该值中的较小值。`timeout_ms` 默认 30000，范围 1–86400000，限制缓冲交换或流式响应头。响应缓存默认关闭。
- `[[site.files]]` 需要 `prefix` 和 `directory`。只挂载可公开的小文件目录。程序同步读取文件，默认单文件上限 8 MiB。所有相对路径以配置文件目录为基准。
- 源站使用主机名时启用 `--dns=y`。HTTPS 需要 `--tls=y`，HTTP/2 需要 `--http2=y`。要启用 HTTPS 监听，在首个站点前添加 `[tls]`，设置 `certificate` 和 `key` 为 PEM 证书链和未加密私钥路径。可在各站点用 `[site.tls]` 覆盖这两个字段。未设置顶层 TLS 时监听明文 HTTP。

## 资源上限和源站

监听器选项写在**所有表之前**。时间为 1–86400000 的整数毫秒值。显式字节上限为 1–2147483647，缓存预算还允许 0，默认关闭。

| 监听器选项 | 默认值 | 作用 |
|:--|:--|:--|
| `max_connections` | 不限 | 所有 worker 合计的 TCP 连接数，最多 10000000，不含 QUIC |
| `max_request_bytes` | 缓冲 1 MiB，流式不限 | 统一限制收到的请求正文，包括流式上传 |
| `accept_timeout_ms` | 5000 | TCP 协议识别、可选 TLS 握手及首个请求头 |
| `request_timeout_ms` | 300000 | 接收请求的时间上限 |
| `send_timeout_ms` | 60000 | 写响应时允许无进展的时长 |
| `drain_timeout_ms` | 30000 | 停机时等待在途请求的时间 |
| `http3` | false | 需要 `--http3=y` 和 `[tls]`，在同端口监听 UDP 并通过 Alt-Svc 宣告 h3 |

下表选项写在对应的 `[[site.proxy]]` 中。连接池与隧道上限按每个 worker、每个上游分别计算。

| 反代选项 | 默认值 | 作用 |
|:--|:--|:--|
| `max_idle_connections` | min(16, max_connections) | 保留的空闲连接数，范围为 0 到 `max_connections` |
| `max_tunnels` | 32 | 升级握手及已建立的隧道数，范围为 0–1000000，0 拒绝升级 |
| `max_response_bytes` | 8388608 | 上游正文上限，响应头发出后超限会中断流 |
| `idle_timeout_ms` | 30000 | 空闲连接超过此时长后不再复用 |
| `fail_timeout_ms` | 1000 | 故障上游的被动摘除时长 |
| `stream_idle_timeout_ms`、`tunnel_idle_timeout_ms` | 60000、300000 | 流式响应头发出后或隧道建立后允许的空闲时长 |
| `stream_timeout_ms`、`tunnel_timeout_ms` | 不限 | 流或隧道的总时长，即使活跃也受限 |
| `preserve_host` | false | 将原始 Host 传给上游，默认使用上游地址 |
| `forwarded` | `"none"` | 默认剥离传入的身份头，可选 `"forwarded"`、`"x_forwarded"` 或 `"both"` 重新生成 |
| `trusted_proxies` | 不信任任何对端 | 启用身份头后可填非空 CIDR 数组，仅保留并扩展来自这些对端的所选字段 |
| `upstream_ca` | 系统根证书 | TLS 上游的 PEM 信任文件，路径相对配置文件，变更后需重启 |
| `cache_bytes` | 0 | 当前挂载点共享的响应缓存预算，仅缓存符合条件的公开 GET 响应 |

WebSocket、SSE 和流式上传可直接使用普通代理路由。HTTPS 源站用 `https://`，可指定私有 CA。客户端直连时省略 `trusted_proxies`。同时使用 HTTP/2 和 HTTP/3 时，构建参数为 `--tls=y --http2=y --quic=y --http3=y`。下面的示例需配合自己的证书文件使用。

```toml
listen = "127.0.0.1:8443"
http3 = true
max_request_bytes = 10485760

[tls]
certificate = "certs/chain.pem"
key = "certs/key.pem"

[[site]]
hosts = ["app.example.com"]

[[site.proxy]]
prefix = "/"
upstreams = ["https://127.0.0.1:9443"]
upstream_ca = "certs/origin-ca.pem"
forwarded = "x_forwarded"
```

`[[site.files]]` 支持 `index`（默认 `"index.html"`，空串禁用目录首页）、`max_file_bytes`（默认 8388608）、`cache_control`（默认 `"no-cache"`，空串省略此头）和 `cache_bytes`（默认 0）。本地缓存与发给客户端的 Cache-Control 独立。两类本地缓存最长保存 60 秒，单个对象上限为 1 MiB。文件修改或删除后仍可能命中旧内容。缓存预算仅计算条目占用，不限制进程总内存。

## 校验和停机

`check` 检查配置、静态目录、证书和编译特性，不绑定端口，不探测上游。未知字段、重复站点和无效配置会导致非零退出。端口冲突在 `run` 时报告。在 POSIX 系统上启用 TLS 后，SIGHUP 只重载证书，失败时保留原证书。修改 TOML 后需重启。SIGTERM 或 Ctrl+C 触发优雅停止，默认等待在途请求最多 30 秒。

[systemd 服务样例](paced.service)使用 `/usr/local/bin/paced` 和 `/etc/pace/pace.toml`，启动前检查配置，用动态用户在非特权端口运行。将文件放在家目录之外并保证该账户可读。私钥可通过 `SupplementaryGroups=` 指定专用组并限制读取权限。`TimeoutStopSec` 应大于排空时长。仅在部署 TLS 时取消 `ExecReload` 的注释，此后 `systemctl reload paced` 发送 SIGHUP，证书重载结果见服务日志。未编入 TLS 的程序收到此信号会退出。

运行 `python3 tests/gateway/paced.py /path/to/paced` 验证最小构建。启用 TLS 的构建需追加 `--tls`，使用链接 OpenSSL 的 Python。macOS 自带 LibreSSL 2.8.3 在本机未通过 PACE 的 TLS 1.2 EMS 和安全重协商检查。启用 HTTP/3 时追加 `--http3`。可追加 `--curl /path/to/curl`，使用支持相应协议的 curl 验证实际协商的 HTTP/2 以及选用的 HTTP/3。
