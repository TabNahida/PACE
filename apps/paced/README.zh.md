<!-- source-hash: 360d6fa28546 -->
# paced 配置与运行

[English](README.md) · [示例配置](pace.toml) · [网关行为](../../docs/reference/gateway/README.zh.md)

`paced` 是使用 TOML 配置的前台 HTTP 服务器。构建默认关闭。启用时仅程序依赖 toml++ 3.4.0，PACE 库仍使用原有的 C++20 构建。

## 解包后运行

先查看 `manifest.json` 中的目标架构、所需运行库和校验值。在解包目录中试运行随附的[静态站点](static.toml)。

```sh
./paced --version
./paced --features
./paced check -c static.toml
./paced run -c static.toml
```

访问 `http://127.0.0.1:8080/`，按 Ctrl-C 停止服务。如需向两个源站转发，编辑 `pace.toml`，
将 `check` 和 `run` 使用的文件名都改为 `pace.toml`。`--features` 输出的 JSON 列出程序编入的协议。
TOML 中启用的功能仍需要相应的构建选项。

## 源码构建

请在仓库根目录运行以下命令。

```sh
xmake f -m release --paced=y --http1=y -y
xmake build paced
xmake run -w . paced check -c apps/paced/pace.toml
xmake run -w . paced run -c apps/paced/pace.toml
```

构建 TLS 版本时可选 `--crypto=openssl`（默认）、`--crypto=openssl4` 或 `--crypto=aws-lc`。`paced --version` 显示 PACE 版本和主密码学提供方，未启用密码学模块时显示 `none`。[可选的 Botan 签名实现](../../docs/reference/crypto/README.zh.md)不改变 TLS 提供方。

示例在 `127.0.0.1:8080` 监听。先在本机 9001、9002 端口启动两个 HTTP 源站，在另一个终端请求 `curl -H 'Host: localhost' 'http://127.0.0.1:8080/api/items?q=1'`。重复请求时，两个源站轮流收到 `/api/items?q=1`。没有源站时可将示例中的整个 `[[site.proxy]]` 段替换为下方的静态目录配置，在配置旁建立 `public/index.html`，然后请求 `/`。

```toml
[[site.files]]
prefix = "/"
directory = "public"
```

## 在独立构建中使用 PACE

用 C++20、toml++ 和已安装的 PACE 头文件编译 `main.cpp` 和 `observe.cpp`，链接 `pace_http1` 及其依赖，功能宏与库保持一致。应用只需要自己的 `observe.hpp` 和公开头文件。

在 Linux 或 macOS 上准备一份 [repo-xmake](https://github.com/TabNahida/repo-xmake) 本地检出，在 PACE 根目录执行以下命令即可复现[独立构建检查](../../.github/workflows/package.yml)。完整版进程测试需要 `aioquic`，CI 固定使用 1.9.3。

```sh
export PACE_PACKAGE_REPO=/path/to/repo-xmake
work=$(mktemp -d)
sh scripts/check_paced_standalone.sh minimal "$work/minimal"
sh scripts/check_paced_standalone.sh full "$work/full"
```

脚本每次都用当前 PACE 源码在新目录中安装包，再用 toml++ 编译[独立应用](../../tests/package/paced.lua)。最小版只提供 HTTP/1。完整版还启用 OpenSSL、HTTP/2、HTTP/3 和 DNS，在 Linux 上额外启用 io_uring。测试逐项核对功能列表并实际启动服务。

`pace::http::parse_listen_endpoint` 解析数字监听地址，不查询 DNS。启动服务前，将[网关观察器](../../include/pace/gateway/observer.hpp)的共享指针传给 `app.observe(sink)`。多个 worker 可以并发调用 `start`。回调应避免阻塞，需要保留的借用数据应在返回前复制。每次选择上游时调用请求记录的 `selected`，处理函数退出时调用一次 `finish`。完成状态只描述处理结果，无法确认客户端是否收到数据。分发前的解析失败计入连接统计。

## 配置规则

- 顶层 `listen` 必填，支持单个数字地址和端口，如 `127.0.0.1:8080` 或 `[::1]:8080`。端口范围为 1–65535。通配地址可能同时开放 IPv4 和 IPv6。可选 `workers` 默认 1，范围 1–256。`max_requests_per_connection` 默认 1000，范围 1–10000000，对每个 HTTP/1、HTTP/2 或 HTTP/3 连接分别生效。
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
| `relay_threshold` | 0 | POSIX 明文 HTTP/1.1 直连代理可设为 `131072`，对达到阈值且长度已知的 GET 200 响应边读边发。仅限无请求正文且未启用缓存的路径。发出后若截断会断开连接。0 保留缓冲 |
| `max_response_bytes` | 8388608 | 上游正文上限，响应头发出后超限会中断流 |
| `idle_timeout_ms` | 30000 | 空闲连接超过此时长后不再复用 |
| `fail_timeout_ms` | 1000 | 故障上游的被动摘除时长 |
| `stream_idle_timeout_ms`、`tunnel_idle_timeout_ms` | 60000、300000 | 流式响应头发出后或隧道建立后允许的空闲时长 |
| `stream_timeout_ms`、`tunnel_timeout_ms` | 不限 | 流或隧道的总时长，即使活跃也受限 |
| `preserve_host` | false | 将原始 Host 传给上游，默认使用上游地址 |
| `upstream_authority` | 未设置 | 固定上游 Host 或 :authority，例如 `"backend:8080"`。不能与 `preserve_host = true` 同用。连接地址和 TLS 验证名称不变 |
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

## 指标和访问日志

两项默认关闭。将可选的配置表放在顶层选项之后、第一个站点之前。仅需指标时保留表内的 `listen` 即可，仅需日志时删除表内的 `listen`。

```toml
[observability]
listen = "127.0.0.1:9090"
access_log = "access.jsonl"
queue_capacity = 4096
log_client_ip = false
```

管理监听器使用独立的 I/O 上下文，最多允许 32 条 TCP 连接，仅接受 `127.0.0.1` 或 `[::1]`，端口必须与业务端口不同。绑定失败会终止启动。管理端点没有认证，请仅在本机访问，不要通过公开路由转发。

```sh
curl http://127.0.0.1:9090/healthz
curl http://127.0.0.1:9090/metrics
```

`/healthz` 在管理监听器运行时返回 `ok`，不探测源站。`/metrics` 提供 Prometheus 文本，抓取请求不计入业务指标。站点标签使用配置中第一个规范化主机名或 `_default`。上游标签另含配置前缀及从 1 开始的挂载点内上游序号。请求路径、任意 Host 和客户端地址不会成为指标标签。

| 指标 | 说明 |
|:--|:--|
| `paced_tcp_connections_active`、`paced_tcp_connections_total`、`paced_tcp_connections_rejected_total` | 业务 TCP 当前连接数、累计接纳数和达到容量上限的拒绝数，不含 QUIC 和管理监听器 |
| `paced_build_info{crypto="…"}` | 当前构建的主密码学提供方，值为 1 |
| `paced_upstream_connections_open`、`paced_upstream_connections_idle`、`paced_upstream_connections_created_total` | 按上游汇总所有 worker 持有、空闲和累计成功建立的 HTTP/1 连接。持有数包含空闲数，空闲连接在借出或清理前一直计入池中 |
| `paced_quic_connections_active`、`paced_quic_connections_total`、`paced_quic_accept_errors_total` | HTTP/3 当前处理及累计接纳的 QUIC 连接数，以及监听器报告的可恢复接纳错误。不含握手中的连接和被静默丢弃的数据包 |
| `paced_tls_handshake_failures_total` | 正常排空期间以外的 TCP TLS 握手失败次数 |
| `paced_protocol_errors_total{protocol="http1"}` | 标签为 `http1`、`http2`、`http3`。统计 HTTP/1 解析和大小限制拒绝，以及 HTTP/2、HTTP/3 的流和连接协议错误。应用返回的错误状态和正常断开不计入 |
| `paced_requests_total`、`paced_requests_active`、`paced_aborted_total` | 按状态码类别统计的已结束请求、处理中请求及异常中断数 |
| `paced_request_duration_seconds` | 累计耗时直方图，桶边界从 100 µs 到 10 秒，另含 +Inf |
| `paced_upstream_requests_total`、`paced_upstream_requests_active`、`paced_upstream_aborted_total`、`paced_upstream_request_duration_seconds` | 按选中的上游汇总同一请求的处理指标。命中缓存或选站后未分配上游的请求不计入上游统计 |
| `paced_cache_hits_total`、`paced_upstream_reuses_total` | 反代缓存命中数及最后一次尝试复用 HTTP/1 上游连接的次数 |
| `paced_access_log_dropped_total`、`paced_access_log_write_failures_total` | 入队前丢弃的记录数，以及写入或刷新失败的批次所含记录数 |

按站点估算 p99 可用 `histogram_quantile(0.99, sum by (le, site) (rate(paced_request_duration_seconds_bucket[5m])))`。指标保存在内存中，重启清零。

访问日志按追加模式写入，每个处理过的请求一行 JSON。字段包含结束时间（Unix 毫秒）、站点、方法（最多 32 字节）、原路径（最多 2048 字节）、协议、状态码、处理耗时（微秒）、前缀、上游序号（未分配时为 0）、连接复用、缓存命中和中断标志。默认不记录请求头、查询参数、正文和客户端 IP。`log_client_ip = true` 可记录套接字对端地址，不读取转发头。路径本身可能包含敏感信息，请将日志保存在静态目录之外并限制读取权限。

POSIX 明文 HTTP/1.1 直连代理的计时持续到下游写完或中断。日志额外记录 `bytes_sent`（下游 TCP 已接受的最终响应字节数，含头部和部分写入，不含 1xx）、`body_bytes_sent`（仅正文，不含分块格式和尾部字段）和 `relayed`（是否已开始边读边发）。这些计数无法确认对端已收到数据。其他路径在站点处理器退出时结束计时，省略这三个字段。响应头发出前中断记为状态 0。进入站点处理器之前的解析失败、准入拒绝和 TLS 握手失败不生成访问日志。

队列容量为 1–65536 条。启动时预留两个批次的空间，后台线程写上一批时，工作线程可继续填充下一批。队列满时丢弃新记录。后台线程最多等待 10 毫秒来合并记录，积累到队列容量的一半（向下取整，最少 1 条，最多 512 条）时提前写入。如果这段时间没有新记录，线程会休眠到下一条记录到达或服务停机。正常停机会排空并刷新日志，不调用 `fsync`。`check` 不创建文件，`run` 需要写入权限。使用 systemd 时可启用样例中的 `LogsDirectory` 并设置 `access_log = "/var/log/paced/access.jsonl"`。轮转文件后需重启以重新打开日志。

## 校验和停机

`check` 检查配置、静态目录、证书和编译特性，不绑定端口，不探测上游。未知字段、重复站点和无效配置会导致非零退出。端口冲突在 `run` 时报告。在 POSIX 系统上启用 TLS 后，SIGHUP 只重载证书，失败时保留原证书。修改 TOML 后需重启。SIGTERM 或 Ctrl+C 触发优雅停止，默认等待在途请求最多 30 秒。

[systemd 服务样例](paced.service)使用 `/usr/local/bin/paced` 和 `/etc/pace/pace.toml`，启动前检查配置，用动态用户在非特权端口运行。将文件放在家目录之外并保证该账户可读。私钥可通过 `SupplementaryGroups=` 指定专用组并限制读取权限。`TimeoutStopSec` 应大于排空时长。仅在部署 TLS 时取消 `ExecReload` 的注释，此后 `systemctl reload paced` 发送 SIGHUP，证书重载结果见服务日志。未编入 TLS 的程序收到此信号会退出。

运行 `python3 tests/gateway/paced.py /path/to/paced` 验证最小构建。启用 TLS 的构建需追加 `--tls`，使用链接 OpenSSL 的 Python。macOS 自带 LibreSSL 2.8.3 在本机未通过 PACE 的 TLS 1.2 EMS 和安全重协商检查。启用 HTTP/2 时追加 `--http2` 验证帧解析错误，启用 HTTP/3 时追加 `--http3`。安装 aioquic 1.9.3 后再加 `--aioquic` 可验证 QUIC 连接和 HTTP/3 协议错误。可追加 `--curl /path/to/curl`，使用支持相应协议的 curl 验证实际协商的 HTTP/2 以及选用的 HTTP/3。


## 为本机构建打包

在 Linux ARM64、Linux x86-64 或 macOS 上，进入构建该程序的源码目录，运行
`python3 scripts/package_paced.py /path/to/paced`。脚本在临时目录中检查程序构建信息、两份样例配置和动态库，
然后将压缩包和 SHA-256 校验文件写入 `build/distributions/`。额外链接的库可以用 `--notice 路径` 添加声明文件。
包内包含程序、本地静态站点、代理配置、中英文手册和许可文本。systemd 单元供 Linux 使用。
运行时请匹配操作系统、架构及系统运行库。进入压缩包所在目录，在 Linux 上用
`sha256sum -c 文件名.tar.gz.sha256` 校验，在 macOS 上用 `shasum -a 256 -c 文件名.tar.gz.sha256`。

在源码目录运行
`sh scripts/check_paced_bundle.sh /path/to/paced build/distributions --crypto openssl --tls --http2 --http3`
可按构建工作流的方式验证压缩包。请传入预期的密码学提供方及已启用的协议。仅支持明文 HTTP/1 时，
输出目录后面只需要 `--crypto none`。脚本核对校验值、解包并对解包后的程序运行进程测试。
手动触发构建工作流时，任务会保留通过验证的压缩包和校验文件。
