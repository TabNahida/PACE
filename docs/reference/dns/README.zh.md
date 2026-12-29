<!-- source-hash: 440542600402 -->
# DNS（`pace/dns.hpp`）

[English](README.md) · [参考手册](../README.zh.md)

## 概览

启用 `dns` config（`dns = true`），即可使用 PACE 的异步存根解析器。地址查询优先处理数字地址和 hosts 条目，再向配置的递归服务器发送请求。系统配置和 hosts 文件同步读取，网络 I/O、重试和截止时间由反应器驱动。

| 头文件 | 内容 |
|:--|:--|
| `<pace/dns.hpp>` | 下列全部内容 |
| `<pace/dns/resolver.hpp>` | `resolver`、`resolver_options`、`resolution`、`address`、`family`、`cache`、`transport`、`custom_transport`、`custom_dns_transport`、`plaintext_transport`、`errc`、`resolve`、`async_resolve`、`default_servers`、`set_default_servers` |
| `<pace/dns/records.hpp>` | `record_type`、`to_string`、`record`、`answer`、`name_server`、`start_of_authority`、`mail_exchange`、`service_location`、`service_binding`、`service_parameter`、`caa_property`、`tls_association` |
| `<pace/dns/encrypted.hpp>` | `dns_over_tls`、`dns_over_https`、`dns_over_quic` 及其选项，仅在带 PACE TLS 的构建中提供 |

## 示例

```cpp
#include <pace/dns.hpp>

pace::task<void> lookup(pace::io_context& io)
{
    pace::dns::resolver resolver(io);
    auto addresses = co_await resolver.resolve("example.com.");
    auto bindings = co_await resolver.query("example.com.", pace::dns::record_type::https);
}
```

### `resolve` 和 `async_resolve`

`co_await dns::async_resolve(hostname, family, options)` 在当前上下文上做一次查询，也可用第一个参数显式指定上下文。任务持有查询参数。在普通线程上，阻塞形式 `dns::resolve(hostname, family, wait, options)` 在新建的上下文中、于 `blocking_options` 预算（默认 30 秒）内执行同样的查询；在运行中的上下文里调用会抛出 `std::logic_error`。默认的 `family::any` 会并发查询同一搜索候选名称的 IPv4 和 IPv6。一个地址族成功后，最多再等另一个地址族 50 ms，且不超过剩余查询时间的一半。等待期结束后，尚未完成且可缓存的查询继续在后台运行。成功返回的 `dns::resolution` 包含规范名 `canonical_name` 和至少一个去重后的数字地址，每个地址都是 `dns::address`，其 `type` 为 `family::ipv4` 或 `family::ipv6`。其 `ttl`（`std::chrono::seconds`）是地址记录及通向它们的 CNAME 中最小的 TTL，`family::any` 时取两个地址族中的最小值，便于调用方自行缓存结果。命中缓存时为剩余寿命，与记录的 TTL 一样受读取方缓存上限约束。数字地址、`localhost` 名称和 hosts 条目报告 0。

要建立连接，可直接调用 `tcp::connect(hostname, port, client_options)`。它并发解析两个地址族。如果 IPv4 先回答，最多等待 IPv6 50 ms；之后交替使用两个族的可用地址，前一连接仍在等待时，间隔 250 ms 启动下一次尝试。首个连接成功后取消其余尝试并返回套接字。

### `resolver`

一个解析器可以在所属上下文并发执行多个 `resolve`、`query` 和 [`exchange`](#exchange)。`cancel()` 或析构会取消当前所有查询。单个任务可通过继承的取消令牌取消。已脱离调用方的缓存刷新可在解析器析构后完成。`context()` 返回所属上下文，该上下文须比查询任务长寿。
与套接字的 `close()` 一样，`cancel()` 和析构须在所属上下文上执行（或在该上下文未运行时执行），它们不检查所在线程。解析器可以移动：移入的解析器接管查询，被移出的解析器只能析构、被赋值，或调用 `context()` 和 `cancel()`。给解析器赋值会先取消它自己的查询。

### `query`

`resolver.query(name, record_type)` 返回 `answer`，包含规范名和匹配的 IN 记录。每条记录都带有所有者名称、类型、TTL（`std::chrono::seconds`）和数据。命中缓存时，返回的 TTL 受应答链的剩余寿命和读取方的缓存上限约束。

`record_type` 可以保存没有对应枚举项的 16 位类型码。例如，私有类型 65280 可以写作 `static_cast<record_type>(65280)`。
`dns::to_string(type)` 对有枚举项的类型返回大写助记符，其余返回 `TYPE65280` 这样的十进制名称。
查询未解码的类型时，解析器照常跟随别名并缓存应答。参见 [RFC 3597](https://www.rfc-editor.org/rfc/rfc3597#section-5)。

`query` 每次只能查询一种数据记录。传入保留码 0 和 65535、OPT、TKEY、TSIG、IXFR、AXFR、MAILB、MAILA 或 ANY
时会在发包前抛出 `std::invalid_argument`。转发 ANY 查询请使用 [`exchange`](#exchange)。两个接口都不支持区传送。
参见 [RFC 6895](https://www.rfc-editor.org/rfc/rfc6895#section-3.1)。

| 类型 | 访问器 | 返回值 |
|:--|:--|:--|
| A、AAAA | `as_address()` | 数字地址字符串 |
| NS | `as_ns()` | `name_server`，`target` 为名称服务器的域名 |
| CNAME、PTR | `as_name()` | 目标名称字符串 |
| SOA | `as_soa()` | `start_of_authority`，包含 `mname`、`rname`、`serial`、`refresh`、`retry`、`expire` 和 `minimum` |
| TXT | `as_txt()` | 每个 character-string 一个 `std::vector<std::byte>`，保留各段边界 |
| MX | `as_mx()` | `mail_exchange`，包含优先级和邮件交换主机 |
| SRV | `as_srv()` | `service_location`，包含优先级、权重、端口和目标 |
| TLSA | `as_tlsa()` | `tls_association`，包含 `usage`、`selector`、`matching_type` 和二进制 `association_data` |
| HTTPS、SVCB | `as_service_binding()` | `service_binding`，包含优先级、目标和按键排序的 `service_parameter` 键值对；每个值都是线路格式的 `std::vector<std::byte>` |
| CAA | `as_caa()` | `caa_property`，包含 `flags`、保留原始拼写的 `tag` 和二进制 `value` |
| 其他数据类型 | `as_raw()` | `std::vector<std::byte>`，保存原始 RDATA 字节。旧式记录中可能含有相对于原应答报文的压缩指针 |

访问器返回记录中值的借用指针，记录类型不匹配时返回 `nullptr`。RDLENGTH 为零的未解码记录仍会让 `as_raw()` 返回指向空向量的非空指针。
从 1.5 起，NS、SOA、CAA、TLSA 和未解码的 RDATA 放在可选的只读扩展 `record::extension` 中。这些记录的 `record::data` 保留默认空字符串。
原有五种备选类型不变，旧的穷尽式 `std::visit` 仍能编译。请用访问器读取新类型，并重新编译跨二进制边界传递记录的代码。

NS 和 SOA 的名称可以压缩。SOA 的 `rname` 保持 DNS 名称形式，四个时间字段均以秒为单位。
只有权威区段里的 SOA 用于确定负缓存寿命，直接查询 SOA 返回记录自身的 TTL。参见 [RFC 1035](https://www.rfc-editor.org/rfc/rfc1035#section-3.3.13)。

CAA 标签必须非空，且只能含 ASCII 字母和数字。属性值可以为空。TLSA 需要三个单字节代码和非空的关联数据。
PACE 保留未识别的代码。摘要长度检查、DNSSEC 验证和证书策略由调用方负责。
参见 [RFC 8659](https://www.rfc-editor.org/rfc/rfc8659#section-4.1) 和 [RFC 6698](https://www.rfc-editor.org/rfc/rfc6698#section-2.1)。

解码后的名称用 `\046` 等十进制转义表示标签内部的点。输入也接受反斜杠后跟非数字字符，例如 `www\.test.example` 有两个标签。开启大小写随机化后，解析器先校验报文中回显的拼写，再为应答恢复原问题的大小写。对于 `service_binding`，`alpn()` 返回服务公布的协议标识，`ipv4hint()` 和
`ipv6hint()` 返回数字地址字符串。参数缺失时返回空列表。`port()` 返回可选端口，`ech()` 返回可选的
`std::span<const std::byte>`，指向包含长度前缀的 ECHConfigList。此视图借用记录中的数据。ServiceMode 中的未知键可通过 `parameters` 读取。所查 ServiceMode 应答的参数格式无效时，查询报告格式错误。AliasMode 忽略参数列表。解码器接受压缩的 SRV 目标，SVCB 和 HTTPS 目标必须使用非压缩形式。[RFC 9460](https://www.rfc-editor.org/rfc/rfc9460)、
[RFC 9848](https://www.rfc-editor.org/rfc/rfc9848)

地址和指定类型的查询会跟随 CNAME 链。直接查询 CNAME 会返回别名记录。末标签为 `localhost` 的地址查询在本地返回 `127.0.0.1` 或 `::1`，末标签为 `onion` 的名称在本地返回 NXDOMAIN。这些规则也适用于 CNAME 目标。以点结尾的名称按绝对名称处理。查询 PTR 时请传入反向 DNS 名称。

### `exchange`

```cpp
task<std::vector<std::byte>> resolver::exchange(std::span<const std::byte> message);
```

转发一条完整的 DNS 查询报文（例如 DNS 劫持从客户端收到的报文），返回上游的应答报文。查询可以是任意类型（NS、SOA、CAA、DS……），可带任意标志和 EDNS 选项，包括 DO 位；但操作码必须是 QUERY，恰好有一个 IN 类问题，且不能是区域传送（AXFR 或 IXFR，其应答是一串报文），否则抛出 `std::invalid_argument`。调用返回前会复制报文。

查询经配置的上游和传输发往配置的服务器，重试次数、单次尝试超时、服务器轮换和机会主义明文回退都与 `query` 相同。每次尝试把报文 ID 换成随机值（DoH 和 DoQ 上为 0），并像 `query` 一样检查应答带有该 ID 和相同的问题；不带问题的 FORMERR 或 NOTIMP 应答按 ID 匹配。换 ID 会使 SIG(0) 签名失效；TSIG 记录了原始 ID，不受影响。除此之外报文按原样发送：不做大小写随机化，明文 DNS 上不做其他改动。在 DoT、DoH 和 DoQ 上，位于报文末尾且没有填充选项的 OPT 记录会加上 EDNS 填充，补齐到 128 字节的倍数；在 DoH 和 DoQ 上，其 UDP 载荷大小还会像解析器自己的查询一样提高到 65535。被截断的 UDP 应答会改用 TCP 重试；没有 TCP 可用时（没有 `open_stream` 的 `custom_dns_transport`），直接返回截断的应答，若是数据报路径截短的则置上 TC 位。经 TCP、DoT、DoH 或 DoQ 收到的应答可能超过客户端声明的 UDP 载荷大小，经 UDP 应答的劫持须自行截断。

应答按到达时的字节原样返回，只把 ID 换回调用方的 ID。只检查其结构（首部、问题、记录与 RDLENGTH 边界、OPT），因此 `query` 会拒绝的记录数据也会原样转交。NOERROR 和 NXDOMAIN 应答立即返回。其他 RCODE（SERVFAIL、REFUSED、FORMERR……）的应答会像普通查询一样继续尝试下一台服务器或下一次重试；若没有服务器给出 NOERROR 或 NXDOMAIN，就返回最后一条这样的应答，调用方可以把上游的错误转告客户端。只有没有任何服务器返回匹配的应答时，`exchange` 才抛出最后一次尝试的错误：应答格式错误或经流传输的应答与查询不符时为 `dns::errc::bad_response`，超时为 `std::errc::timed_out`（与普通查询一样，不匹配的 UDP 数据报会被忽略），或其他传输错误。

`exchange` 不读写缓存，调用之间不合并请求，也不使用搜索列表、hosts 文件以及 `localhost`、`onion` 名称的本地应答。

### `resolver_options`

`dns::resolver_options` 是聚合体，请按以下顺序用指定初始化器设置。无效值会让解析器构造函数抛出 `std::invalid_argument`。

| 成员 | 行为 |
|:--|:--|
| `servers` | `std::vector<std::string>`，每个元素一个数字端点，例如 `{"127.0.0.1:5353", "[::1]:5353"}`，不能是主机名。省略端口时使用 53，或加密上游的端口。为空时使用[系统配置](#系统配置)。显式服务器会替换整个系统配置：不读取平台的搜索列表、`ndots` 和尝试次数选项，名称按原样查询 |
| `upstream` | 可选的上游传输（`dns_over_tls`、`dns_over_https`、`dns_over_quic`、[`custom_dns_transport`](#自定义传输)、`proxy::udp_dns_transport`）。DoT、DoQ 和自定义传输须指定数字服务器地址 |
| `plaintext` | 明文 DNS 的传输方式：`plaintext_transport::udp_with_tcp_fallback`（默认）或 `plaintext_transport::tcp` |
| `timeout` | 包含重试的总期限，默认 5 秒，允许 (0, 24 小时] |
| `tries` | `std::optional<unsigned>`，每服务器尝试次数，范围 1–10。为空时：使用默认服务器则沿用平台的尝试次数，否则为 2 |
| `tcp_idle_timeout` | 持久 DNS 连接的空闲期限上限，默认 10 秒，范围为 (0, 24 小时] |
| `randomize_case` | 随机化问题中 ASCII 字母的大小写，并要求应答原样回显；默认关闭 |
| `max_ttl` | 正负缓存的生存时间上限，默认 1 小时；设为零可绕过缓存 |
| `shared_cache` | `std::optional<dns::cache>`：显式缓存，构造时传入 `io_context` 或 `runtime`。`cache` 的副本共享同一缓存 |

地址查询在展开搜索域之前先用原名检查平台的 hosts 文件。搜索域列表中的根后缀（`.`）表示在该位置尝试原名。TCP 和 HTTP/3 只对首个解析成功的候选名称的地址发起连接竞速。

### 系统配置

未设置 `servers` 和 `upstream` 的解析器在查询首次需要服务器时读取系统配置：

| 平台 | 服务器、搜索列表和选项 |
|:--|:--|
| Linux、FreeBSD | 从 `/etc/resolv.conf` 读取 `nameserver`、`search`/`domain`，以及 `ndots`、`timeout`、`attempts`、`rotate` 和 `no-rotate` 选项；其他选项会被忽略 |
| macOS | `/etc/resolv.conf`，再用 SystemConfiguration 的全局服务器和搜索列表覆盖；SystemConfiguration 没有服务器时使用 libresolv 报告的服务器 |
| iOS | 可读时使用 `/etc/resolv.conf`，再用 libresolv（`res_ninit`、`res_getservers`）报告的当前网络的服务器、搜索列表和 `ndots` 覆盖 |
| Windows | 活动网卡的 DNS 服务器，按地址及接口作用域去重，并跳过三个旧式站点本地占位地址；搜索时依次使用全局搜索列表、主 DNS 后缀及网卡连接后缀 |
| Android | 没有服务器，见下文 |

找不到服务器时，解析器使用 `127.0.0.1:53`。hosts 文件为 `/etc/hosts`（在 Android 上即其链接到的
`/system/etc/hosts`）或 `%SystemRoot%\System32\drivers\etc\hosts`。

`dns::set_default_servers(servers)` 为所有未设置 `servers` 和 `upstream` 的解析器替换平台的服务器，包括 PACE 内部
创建的解析器（代理服务端、代理主机名、URL 辅助函数）。参数是与 `resolver_options::servers` 格式相同的列表，某项无效时抛出
`std::invalid_argument`，并保留原先的服务器。搜索列表和选项仍来自平台。调用之后开始的查询使用新服务器；传入空列表则恢复使用平台的服务器。
`dns::default_servers()` 返回最近设置的列表（使用平台服务器时为空）。两者都是线程安全的。这是 PACE 唯一的进程级设置，作用于进程中的所有 runtime 和上下文。

**Android** 没有 `/etc/resolv.conf`，从 API 级别 26 起也没有可报告网络 DNS 服务器的原生 API。请把当前网络的
`LinkProperties.getDnsServers()`（通过 `ConnectivityManager` 获取）传给 `dns::set_default_servers`，并在网络变化时再次调用，
或者为每个解析器设置 `resolver_options::servers`。在此之前，需要服务器的查询会抛出带 `std::errc::not_supported` 的
`std::system_error`，消息中会指出这两个 API；数字地址、`localhost` 名称和 hosts 文件条目仍可解析。在 `VpnService` 中，
请传入底层网络的服务器，或隧道自身提供的服务器。

默认传输使用随机 ID 和源端口发送 EDNS0 查询，并核对应答来源和问题。若明文服务器返回不带 OPT 记录的 FORMERR，解析器会在该次尝试的截止时间内用不含 EDNS 的问题重试一次。UDP 应答被截断时，会向同一服务器发起 TCP 查询；同一解析器向该服务器并发回退时复用同一条连接，可按不同于请求的顺序接收应答。空闲达到 `tcp_idle_timeout` 后关闭连接。若连续两个已发送的查询超时，或有 64 个已发送的查询被放弃且仍未收到应答，解析器会更换连接。一次性查询和显式解析器默认共享所属 runtime 的缓存，独立上下文则使用自己的缓存。缓存按上游配置隔离。正缓存取应答链的最短 TTL，负缓存取所属区域 SOA 的 TTL 和 MINIMUM 中的较小值。NXDOMAIN 适用于不存在名称的所有记录类型，NODATA 仅适用于所查类型。
不同 worker 对同一问题使用相同上游和重试设置时共享进行中的查询，TTL 上限为零时也可合并请求。各调用方独立计时，最后一个等待者取消时也会取消上游请求，但因双栈等待期结束而留在后台刷新缓存的请求除外。

## DNS over TLS

启用 `dns = true` 和 PACE TLS 即可构建加密传输。可通过 `tls = true`、`quic = true` 或
`http3 = true` 启用 PACE TLS。在 `resolver_options::servers` 中填写上游的数字地址。TLS 认证名省略末尾的点，例如 `resolver.example`。DoT 默认端口为 853。自定义 DoT 端口须与明文端口和 53 端口分开。
见 [RFC 7858](https://www.rfc-editor.org/rfc/rfc7858)。

- **严格模式（默认）**。将 `options.upstream` 设为 `dns::dns_over_tls("resolver.example", tls_config)`。第三个参数
  `dns::dot_options` 包含 `profile`（默认 `privacy_profile::strict`）和 `plaintext_port`。
  每条连接都必须验证配置的 TLS 对端名。PACE TLS 默认使用系统信任根。私有 CA 通过 `tls::config::trust`
  配置，自定义信任策略可使用 TLS 的证书固定值或验证回调。TLS 验证或连接失败且重试耗尽时，查询失败。
- **机会模式（显式启用）**。将 `{.profile = dns::privacy_profile::opportunistic}` 作为第三个参数。提供对端名且启用验证时，
  解析器先尝试经过验证的 TLS；证书验证失败后，可重试未经验证的 TLS。传入空名称时，直接使用未经验证且省略 SNI 的 TLS。
  若无法建立 TLS 连接，解析器可以向同一数字地址的 53 端口发送明文 DNS，也可以通过 `dot_options::plaintext_port` 指定单独的明文端口。
  明文查询采用通常的 UDP/TCP 策略。建立 TLS 连接最多使用本次上游尝试的一半时间，为明文查询留出时间。
  已建立的 TLS 连接上收到的 DNS 错误或畸形应答按 DNS 失败处理。机会模式可能暴露查询并接受伪造应答。
  需要验证上游身份并加密 DNS 时，请使用严格模式。见 [RFC 8310](https://www.rfc-editor.org/rfc/rfc8310)。

每个持久的 `dns::resolver` 为每个上游端点最多保留一条空闲 DoT 连接。并发查询可分别新建连接。
DoT 查询携带零长度的 EDNS0 Keepalive 请求，并在添加两字节的 TCP 长度前缀之前填充到 128 字节的整数倍。
服务端通告的空闲期限可缩短本地上限；期限为零时，在收到应答后关闭连接。没有 Keepalive 应答时使用
`tcp_idle_timeout`。对端已关闭空闲连接时，解析器会重新连接。
见 [RFC 7828](https://www.rfc-editor.org/rfc/rfc7828) 和 [RFC 8467](https://www.rfc-editor.org/rfc/rfc8467)。

## DNS over HTTPS

启用 `dns` 和 `tls`。通过 `http2 = true, tls = true` 启用 HTTP/2，通过 `http3 = true` 启用 HTTP/3。
将 `options.upstream` 设为 `dns::dns_over_https("https://resolver.example/dns-query{?dns}", tls_config)`。
证书验证使用 HTTPS 主机名。可在 `resolver_options::servers` 中指定数字地址。若留空，查询通过后台系统解析获取
HTTPS 主机的引导地址。调用方可在截止时间到达时停止等待。同一传输配置共享成功解析的地址一分钟，
引导失败后会在后续查询中重试。

POST 携带 `application/dns-message` 正文，展开模板时省略 `dns` 值。将 `doh_options::method` 设为
`doh_method::get` 可改用无等号填充的 base64url。请求目标支持 `{?dns}`、`{&dns}` 和 `{dns}`。
两种方法均请求并要求 `application/dns-message` 应答，并使用 EDNS 将 DNS 报文填充至 128 字节的整数倍。

解析器可在已有连接上多路复用查询。若同时编译两种协议，`doh_options::prefer_http3`（默认 true）让
HTTP/3 建连与 HTTP/2 TLS 握手在同一次尝试的预算内竞速。HTTP/3 握手后须在 250 毫秒内打开控制流与 QPACK 流，
并受查询截止时间约束。建连时取消查询，连接池不会保留尚未就绪的连接。
如果对端明确拒绝尚未处理的请求，解析器可在本次尝试的时限内通过新连接重发一次同一查询。

HTTP/2 传输直接使用 `tls::config`，支持 ECH、TLS 版本与组选择、OCSP、客户端证书和票据设置。
配置客户端身份或 TLS 1.2 时使用 HTTP/2。仅编译 HTTP/3 时需要 TLS 1.3 和服务端认证。

正负缓存的寿命受 HTTP `max-age`（若有）限制，并扣除 `Age`。`no-store` 和 `no-cache` 禁止复用。
[RFC 8484](https://www.rfc-editor.org/rfc/rfc8484)、[RFC 8467](https://www.rfc-editor.org/rfc/rfc8467)

## DNS over QUIC

启用 `dns`、自研 TLS 和 `quic = true`（HTTP/3 也会启用 QUIC）。
将 `options.upstream` 设为 `dns::dns_over_quic("resolver.example", tls_config)`，在 `resolver_options::servers` 里填入数字地址。
省略端口时使用 853。解析器使用 ALPN `doq`，每项查询开启一条双向流，发送 ID 为零的 DNS 报文，
带 EDNS 填充及两字节长度前缀，随后发送 FIN。并发查询可复用同一连接，空闲达到 `tcp_idle_timeout` 后关闭。
应答格式错误时以 `DOQ_PROTOCOL_ERROR` 关闭连接。收齐应答后最多等待 FIN 100 毫秒。
若超时，解析器返回已收到的应答，并以 `DOQ_PROTOCOL_ERROR` 关闭连接。对端在打开流时关闭连接，
解析器可继续重试或改用其他服务器。调用方取消查询时，以 `DOQ_REQUEST_CANCELLED` 重置已打开的查询流。

若要允许 0-RTT，设置 `doq_options::allow_early_data = true`，并将 TLS 的 `max_early_data` 设为非零值。
解析器可保存通过认证的会话票据，重连时用于可安全重放的普通查询。元查询禁用 0-RTT。
参见 [RFC 9250](https://www.rfc-editor.org/rfc/rfc9250)。

两种传输都默认采用 `privacy_profile::strict`。将传输选项的 `profile` 设为 `privacy_profile::opportunistic`
可主动启用机会模式。证书认证失败后，解析器可重试不验证证书的加密连接，这次重试省略客户端凭据和 OCSP 请求。
若无法建立加密连接，
可向同一数字地址的独立 `plaintext_port`（默认 53）发送明文 DNS。连接建立阶段使用单次尝试的一半预算。
已开始的加密查询与 0-RTT 尝试继续按加密传输的错误规则处理。需要加密和认证时请选择严格模式。

## 自定义传输

```cpp
struct custom_transport
{
    std::function<task<any_datagram_transport<udp::endpoint>>(const udp::endpoint& server)> open_datagram{};
    std::function<task<any_stream>(const tcp::endpoint& server)> open_stream{};
};

std::shared_ptr<const transport> custom_dns_transport(custom_transport via);
// 另在 dot_options、doh_options 和 doq_options 末尾各有一个 `custom_transport via` 成员
```

DNS 服务器可以经应用自己的出站（如代理协议客户端、VPN 隧道或绑定到某个接口的套接字）访问，而不使用 PACE 的套接字。`dns::custom_transport` 描述访问方式：`open_datagram` 返回通往服务器的数据报路径 [`pace::any_datagram_transport<udp::endpoint>`](../net/transports.zh.md)，`open_stream` 返回已连接到服务器的字节流 [`pace::any_stream`](../net/transports.zh.md)。`udp::socket`、`tcp::stream` 以及任何满足 `datagram_transport` 或 `byte_stream` 的类型都能转换为它们。

- **明文 DNS**：`resolver_options::upstream = dns::custom_dns_transport(via)`，并在 `resolver_options::servers` 中填数字地址（省略端口时为 53）。每个 UDP 查询用 `open_datagram` 打开一条路径，发送查询并等待来自服务器地址和端口的应答，其他数据报会被忽略。被截断的应答经 `open_stream` 改用 TCP 重试。`plaintext_transport::tcp` 或没有 `open_datagram` 的 `via` 让每个查询都走 `open_stream`。每个 TCP 查询独占一条流，读写从不重叠，因此任何流都可以；每台服务器保留一条空闲流供后续查询使用，直到 `tcp_idle_timeout`，对端关闭后会换新流。没有 `open_stream` 时，被截断的应答让普通查询以 `bad_response` 失败（`exchange` 则返回该应答），而 `plaintext_transport::tcp` 会让解析器构造函数抛出 `std::invalid_argument`。两个函数都为空时，`custom_dns_transport` 抛出 `std::invalid_argument`。
- **DNS over TLS**：`dns_over_tls(name, config, {.via = via})` 在 `via.open_stream` 返回的流上运行 TLS，认证方式不变。`via.open_stream` 必须设置，否则抛出 `std::invalid_argument`。
- **DNS over HTTPS**：`dns_over_https(uri, config, {.via = via})` 在 `via.open_stream` 返回的流上运行 TLS 上的 HTTP/2。`via.open_stream` 必须设置，且返回的流须允许同时进行一次读和一次写（`supports_concurrent_io()`；否则关闭该流，查询以 `std::invalid_argument` 失败，且不做明文回退）。此时不使用 HTTP/3，`prefer_http3` 被忽略；不含 HTTP/2 的构建会抛出 `std::invalid_argument`。请在 `resolver_options::servers` 中填数字地址，以免经系统解析器引导 HTTPS 主机。
- **DNS over QUIC**：`dns_over_quic(name, config, {.via = via})` 让每条 QUIC 连接运行在 `via.open_datagram` 返回的一条路径上，`via.open_datagram` 必须设置。PACE 把路径上来自服务器的数据报交给连接，并经路径发送连接的数据包；已有 64 个数据包等待发送时，会像拥塞链路一样丢弃新包。连接结束时（包括 `tcp_idle_timeout` 后）路径随之关闭；为发出最后的数据包会先等待 100 ms，即使某次发送一直不完成也会关闭。
- **机会主义回退**：使用 `privacy_profile::opportunistic` 时，明文回退与 `custom_dns_transport` 一样经同一个 `via` 发送。

两个函数都在解析器的上下文上运行，参数是服务器的数字端点。它们在查询的取消和截止时间范围内运行，且须自行遵守：PACE 无法打断忽略取消的打开操作。它们返回的对象则无需响应任务取消：PACE 不再需要时会调用其 `close()`（不依赖析构，应用的句柄可借此释放会话），查询被取消或到达截止时间时，也会立即关闭该查询正在等待的路径或流。

只有报告的发送方等于服务器端点（地址文本、端口和作用域 ID）的数据报才会被接受，与 PACE 自己的 UDP 查询相同。因此路径应以相同的数字形式报告发送方，并像 PACE 一样为每条路径使用新的随机本地端口，让随机 ID 和端口一起挡住路径外的伪造应答。

缓存按 `transport` 对象区分条目：共用同一个 `custom_dns_transport`（或带 `via` 的加密传输）的解析器共享缓存的应答，通往同一服务器的不同路径则互不共享。缓存条目不持有传输：`via` 及其捕获的对象随使用它们的最后一份选项或解析器一同销毁，并在其所有者的线程上销毁。

```cpp
pace::dns::custom_transport via;
via.open_datagram = [&](const pace::udp::endpoint& server) -> pace::task<pace::any_datagram_transport<pace::udp::endpoint>>
{
    co_return co_await outbound.associate_udp(server); // 应用自己的出站
};
via.open_stream = [&](const pace::tcp::endpoint& server) -> pace::task<pace::any_stream>
{
    co_return co_await outbound.connect(server);
};
pace::dns::resolver plain(io, {.servers = {"192.0.2.53"}, .upstream = pace::dns::custom_dns_transport(via)});
pace::dns::resolver secure(
    io,
    {.servers = {"192.0.2.53"}, .upstream = pace::dns::dns_over_tls("resolver.example", {}, {.via = via})}
);
```

### `error_category`

DNS 错误抛出 `std::system_error`，类别为 `dns::error_category()`，名称为 `pace.dns`。错误码是 `enum class dns::errc` 的值，可转换为 `std::error_code`（`error.code() == dns::errc::not_found`）：`no_data`（1）、`format_error`（2）、`server_failure`（3，SERVFAIL）、`not_found`（4，NXDOMAIN）、`not_implemented`（5）、`refused`（6）和 `bad_response`（10，应答格式错误或与查询不符）。`make_error_code(errc)` 可构造错误码。取消和超时分别报告 `std::errc::operation_canceled` 和 `std::errc::timed_out`。无效的配置或名称抛出 `std::invalid_argument`，在错误的上下文执行查询会抛出 `std::logic_error`。

参见 [DNS 与 TLS 教程](../../tutorial/10-tls-and-dns.zh.md)和 [TCP 参考](../net/tcp.zh.md)。

Windows 上的解析器通过独占绑定保留随机选出的 UDP 源端口。如果本地接口已占用该端口，解析器会另选端口。
