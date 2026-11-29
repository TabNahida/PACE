# DNS（`pace/dns.hpp`）

[English](README.md) · [参考手册](../README.zh.md)

## 概览

启用 `--dns=y` 并依赖 `pace_dns`，即可使用 PACE 的异步存根解析器。地址查询优先处理数字地址和 hosts 条目，再向配置的递归服务器发送请求。系统配置和 hosts 文件同步读取，网络 I/O、重试和截止时间由反应器驱动。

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

### `resolve`

`dns::resolve(hostname, family, options)` 在当前上下文上做一次查询，也可用第一个参数显式指定上下文。任务持有查询参数。默认的 `family::any` 会并发查询 IPv4 和 IPv6。成功返回的 `dns::result` 包含规范名 `canonical_name` 和至少一个去重后的数字地址。

要建立连接，可直接调用 `tcp::connect(hostname, port, client_options)`。它并发解析两个地址族。如果 IPv4 先回答，最多等待 IPv6 50 ms；之后交替使用两个族的可用地址，前一连接仍在等待时，间隔 250 ms 启动下一次尝试。首个连接成功后取消其余尝试并返回套接字。

### `resolver`

一个解析器可以在所属上下文并发执行多个 `resolve` 和 `query`。`cancel()` 或析构会取消当前所有查询。单个任务可通过继承的取消令牌取消。`context()` 返回所属上下文，该上下文须比查询任务长寿。

### `query`

`resolver.query(name, record_type)` 返回 `answer`，包含规范名和匹配的 IN 记录。每条记录都带有所有者名称、类型、以秒计的 TTL 和数据。

| 类型 | `record::data` 的值 |
|:--|:--|
| A、AAAA | 数字地址字符串 |
| CNAME、PTR | 目标名称字符串 |
| TXT | 二进制字符串数组，保留各段边界 |
| MX | `mail_exchange`，包含优先级和邮件交换主机 |
| SRV | `service_location`，包含优先级、权重、端口和目标 |
| HTTPS、SVCB | `service_binding`，包含优先级、目标和按键排序的原始二进制参数 |

地址和指定类型的查询会跟随 CNAME 链。直接查询 CNAME 会返回别名记录。以点结尾的名称按绝对名称处理。查询 PTR 时请传入反向 DNS 名称。

### `options`

| 成员 | 行为 |
|:--|:--|
| `servers` | 空值使用系统配置。显式传入逗号分隔的数字端点（如 `127.0.0.1:5353,[::1]:5353`）会覆盖系统配置并按原名查询 |
| `timeout` | 包含重试的总期限，默认 5 秒，允许 (0, 24 小时] |
| `tries` | 可选的每服务器尝试次数，范围 1–10。缺省取系统配置，回退值为 2 |
| `randomize_case` | 随机化问题中 ASCII 字母的大小写，并要求应答原样回显；默认关闭 |
| `max_ttl` | 正负缓存的生存时间上限，默认 1 小时；设为零可绕过缓存 |
| `shared_cache` | 可选的显式 `dns::cache`，构造时传入 `io_context` 或 `runtime` |
| `upstream` | 可选的加密传输，须同时指定数字服务器端点 |

Unix 读取 `/etc/resolv.conf` 中的 nameserver、search/domain、ndots、timeout、attempts、rotate。macOS 还会通过 SystemConfiguration 获取全局 DNS 设置，Windows 通过 GetAdaptersAddresses 获取活动网卡的 DNS 服务器和后缀。各平台均支持 hosts 文件。

默认传输使用随机 ID 和源端口发送 EDNS0 查询，并核对应答来源和问题。UDP 应答被截断时，会向同一服务器发起 TCP 查询；后续回退可复用该连接。一次性查询和显式解析器默认共享所属 runtime 的缓存，独立上下文则使用自己的缓存。缓存按上游配置隔离。正缓存取应答链的最短 TTL，负缓存取所属区域 SOA 的 TTL 和 MINIMUM 中的较小值。

## DNS over TLS

启用 `--dns=y --native_tls=y` 并依赖 `pace_dns_encrypted`。将 `options.upstream` 设为 `dns::dns_over_tls("resolver.example", tls_config)`，同时在 `options.servers` 中填入服务器的数字地址。默认端口为 853。私有 CA 可通过 `tls::config::trust` 配置。证书验证或传输失败会返回给调用方。

### `error_category`

DNS 错误抛出 `std::system_error`，类别为 `dns::error_category()`，名称为 `pace.dns`。常见数值为 1（无该类型数据）、3（SERVFAIL）、4（NXDOMAIN）、6（REFUSED）、10（应答格式错误）。取消和超时分别报告 `std::errc::operation_canceled` 和 `std::errc::timed_out`。无效的配置或名称抛出 `std::invalid_argument`，在错误的上下文执行查询会抛出 `std::logic_error`。

参见 [DNS 与 TLS 教程](../../tutorial/10-tls-and-dns.zh.md)和 [TCP 参考](../net/tcp.zh.md)。
