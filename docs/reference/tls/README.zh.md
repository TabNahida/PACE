<!-- source-hash: fad95f64c619 -->
# TLS（`pace/tls.hpp`）

[English](README.md) · [参考手册](../README.zh.md)

## 概述

PACE 支持在 TCP 流或其他[字节流](../net/README.zh.md#byte_stream)上验证对端、按域名选择服务端证书、执行 STARTTLS 升级以及按 ClientHello 路由。

| 头文件 | 包 config |
|:--|:--|
| `<pace/tls.hpp>` | `tls = true`（OpenSSL 流） |
| `<pace/tls.hpp>` | `native_tls = true`（原生流） |
| `<pace/crypto.hpp>` | `tls = true` 或 `native_tls = true` |

现有的 OpenSSL 流（`tls = true`）使用 libssl，启用时定义 `PACE_HAS_TLS`。原生流由 PACE 实现 TLS 协议，启用时定义 `PACE_HAS_NATIVE_TLS`。两者均支持 TLS 1.2 和 1.3。构建使用 OpenSSL 3.5.7 或 AWS-LC 5.12.0。启用 `modules = true` 后可以导入命名模块 `pace.tls` 与 `pace.crypto`。

仓库中的示例 `examples/tutorial_tls.cpp` 使用 `tests/certs` 中的测试证书验证一条回环 TLS 连接。这些证书和私钥是
公开的测试素材，绝不能用作部署凭据；测试 CA 只加载到示例的客户端配置中。

```sh
xmake f -m release --tls=y --examples=y --tests=y -y
xmake -y
xmake run tutorial_tls
```

## 原生 TLS

默认原生客户端共享首次使用时加载的只读系统信任根快照。进程运行期间如需重新导入系统信任根，可显式构造新的 `crypto::trust_store`。

启用 `native_tls = true` 即可使用原生流，它会一并带上密码库（`<pace/crypto.hpp>`）。原生引擎负责记录层和握手状态机，`crypto` config 取 `"openssl"`（默认）或 `"aws-lc"`，在编译时选择密码后端。`tls = true` 继续提供现有的 OpenSSL 流。QUIC 和 HTTP/3 会自动启用 PACE TLS，可使用任一密码学提供方。

```sh
xmake f -m release --tls=y --native_tls=y --crypto=openssl --tests=y -y
xmake build
xmake test
```

`tls::config` 默认使用系统信任库，协商 TLS 1.2 或 1.3，首个 ClientHello 提供 X25519MLKEM768 和 X25519。设 `hybrid = false` 可使用经典密钥交换。服务端通过 `identity` 提供证书，或用 `select_identity` 按 SNI 选择证书。客户端可配置 CA、证书或 SPKI pin，以及验证回调。`record_size_limit` 限制协商后接收的受保护记录大小。设置 `certificate_compression = "zlib"` 或 `"brotli"` 启用 TLS 1.3 证书压缩。 原生服务端证书可搭配 PEM/DER 私钥或外部签名回调。

#### 客户端证书

TLS 1.2 和 TLS 1.3 客户端可设置 `tls::config::identity`，也可用 `select_client_identity` 按请求选择凭据。
回调接收 `tls::client_certificate_request`，其中包含服务端接受的 CA 可分辨名称（DER 编码）、签名方案编号、
单独声明的证书签名方案，以及 TLS 1.2 的证书类型。这些视图仅在回调期间有效。返回空指针或选出的凭据不匹配时，
客户端发送空的 Certificate。TLS 1.3 的客户端认证仅在初始握手中进行，意外收到握手后请求时以 `unexpected_message` 失败。

在 PACE TLS 服务端设置 `require_client_certificate = true`。可通过 `trust` 验证客户端证书链，或配置证书固定、
SPKI 固定或 `verify_peer` 回调。信任库按客户端认证用途验证证书链，握手也会验证客户端持有相应私钥。
此设置要求每条连接完成完整握手，并禁用 TLS 会话恢复和早期数据。握手后，`session`、`native_stream` 和 `handshake13`
的 `peer_certificates()` 返回借用的 DER 证书链，叶证书在前。

`crypto::credentials::from_pem_files` 与 `crypto::trust_store::with_roots_from_pem_file` 在文件不可读或内容无效时
抛出错误码为 `std::errc::protocol_error` 的 `std::system_error`。前者也用同一错误报告私钥不匹配。

```cpp
pace::tls::config cfg;
cfg.alpn = {"http/1.1"};
auto stream = co_await pace::tls::connect(io, cfg, endpoint, "example.org");
co_await pace::write(stream, "GET / HTTP/1.1\r\nHost: example.org\r\nConnection: close\r\n\r\n");
```

- **传输。** 对已连接的字节流调用 `native_stream<Transport>::client` 或 `server`，然后等待 `handshake()`。`inspect_client_hello` 在发出 TLS 响应前借用传输，返回可转发或本地回放的完整记录前缀。`session` 接受任意分片的 TCP 记录。`handshake13` 接受完整握手消息，向 QUIC 提供各加密级别的握手消息和分方向的流量密钥。QUIC 根据目标连接 ID 派生 Initial 包密钥。QUIC 使用 PACE 的 TLS 1.3 握手，接受 `tls::config`，可设置证书、信任根、证书固定、验证回调、ALPN、密钥组和密钥日志，并支持 ECH 与 PACE 票据。对可安全重放的请求调用 `connection::connect_early` 可打开双向流。若对端拒绝早期数据，请求会以 1-RTT 发出。接收端可通过 `received_early_data()` 判断流上是否收到早期数据。
- **会话恢复和早期数据。** 服务端跨连接共享 `ticket_keys`。客户端用 `on_ticket` 保存票据，用 `resume` 恢复会话。两端均显式设置 `max_early_data` 后才能使用 0-RTT。服务端校验票据的有效期、年龄、作用域和单次使用状态，也可通过 `accept_early_data` 原子检查共享的防重放缓存。字节流适配器在握手完成后单独交付早期数据。HTTP/1 客户端只允许 GET、HEAD、OPTIONS 使用早期数据；直接发送的早期请求收到 425 后以 1-RTT 重试一次。HTTP/1 和 HTTP/3 服务端对早期数据中的其他方法回复 425 Too Early，其余请求设置 `request.early_data`。反向代理向上游传递 `Early-Data: 1`。
- **ECH。** 客户端通过 `ech_configs` 提供二进制 ECHConfigList。服务端通过 `decryption_keys` 同时配置当前密钥和轮换期间的旧密钥。分离模式下，`serve_ech_frontend(client, keys, route)`（`<pace/tls/ech_split.hpp>`）在不终结 TLS 的前提下解密 ClientHello，按内层服务器名等待 `route(ech_route)` 给出后端，转发 ClientHelloInner（遇到 HelloRetryRequest 时再解密第二个 ClientHello），然后双向转发连接。只在接受前置服务连接的后端上设置 `ech_backend`。解密失败时，路由看到的是外层名称，后端收到原始 ClientHello。分离模式前置服务的握手期限为五秒。收到 HelloRetryRequest 后最多跳过 1 MiB 的早期记录。`ech_frontend::open` 是其下的单连接原语。TCP 连接辅助函数收到经过认证的新配置时，在新连接上重试一次。自行管理传输的调用方可直接处理 `ech_retry`。
- **诊断。** `key_log` 回调接收包含连接密钥的 NSS 格式日志行。`tests/interop` 包含互通测试程序和对端版本。`pace_tls_bench` 是可选的回环握手和批量传输基准。

### 复跑对端互通测试

对端版本见[互通清单](../../../tests/interop/peers.json)。下列变量分别指向构建产物、BoGo runner 和 tlsfuzzer 源码目录。请将 Go 加入 PATH，并使用已安装 tlsfuzzer 依赖的 Python 环境。Go 测试会为各签名算法生成临时回环证书。

```sh
go run tests/interop/go_tls_peer.go "$bins/pace_bogo_shim" tests/certs
python3 tests/interop/native_tls.py "$bins" --bogo "$bogo_runner" --tlsfuzzer "$tlsfuzzer"
python3 tests/interop/native_library_peers.py "$bins" --bssl "$bssl" --nss-bin "$nss_bin" \
    --rustls-client "$rustls_client" --rustls-server "$rustls_server"
```

| 对端 | 驱动实际检查的组合 |
|---|---|
| Go crypto/tls | 每个 PACE 密码后端 264 种组合。双向、四种证书密钥类型、每个身份及协议版本三个套件、三个经典组，TLS 1.3 另含混合组。TLS 1.3 分别开启和关闭 ECH。每个组合检查协商参数、应用数据和第二次连接的恢复状态。另有两个用例分别在 TLS 1.2 和 TLS 1.3 中要求 PACE 客户端提供证书。 |
| OpenSSL / AWS-LC libssl | 两个方向的三个 TLS 1.3 套件与四个组，以及 TLS 1.2 ECDHE-ECDSA 套件。AWS-LC 对端另测 ECH。 |
| BoringSSL | 命令行对端双向验证 ECH 并交换 HTTP 数据。固定版本的 BoGo 选集覆盖记录分片、HelloRetryRequest、KeyUpdate、RSA-PSS，以及开启或关闭 ECH 时的 0-RTT。 |
| rustls-ffi | 两个方向各测六个套件。rustls 客户端还检查实际恢复，并分别对三个 TLS 1.3 套件使用 ECH。 |
| NSS | 客户端和服务端各测六个套件，另测双向 ECH。 |
| tlsfuzzer | 每个 TLS 1.3 套件都验证完整握手，以及要求 PSK-DHE 恢复的会话。 |
| PACE QUIC | 三个 TLS 1.3 套件、UDP 上的 ECH、票据交付、0-RTT 接受，以及再次使用同一票据时的 1-RTT 交付。 |

## 概要

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>
#include <pace/tls.hpp>

#include <iostream>

// 服务器：包装每个接受的 TCP 流并完成握手。
pace::task<void> serve_one(pace::tcp::listener& listener, const pace::tls::context& server)
{
    auto connection = co_await pace::tls::accept(co_await listener.accept(), server);
    co_await pace::write(connection, "hello\n");
    co_await connection.shutdown();
}

// 客户端：用系统信任库验证 "api.example.com" 的证书。
pace::task<void> client(pace::tcp::endpoint address)
{
    pace::tls::context configuration;
    configuration.set_alpn_protocols({"http/1.1"});
    auto connection = co_await pace::tls::connect(address, "api.example.com", {.tls = &configuration});
    std::cout << "ALPN: " << connection.selected_protocol() << '\n';
    std::cout << co_await pace::read_exact(connection, 6);
    co_await connection.shutdown();
}
```

## 类型

### 枚举与别名

```cpp
enum class role
{
    client,
    server
};
enum class trust_source
{
    system,
    application
};
enum class sni_policy
{
    use_default,
    reject
};
enum class pin_type
{
    leaf_certificate,
    subject_public_key_info
};
using sha256_digest = std::array<std::byte, 32>;
using verification_callback = std::function<bool(std::span<const std::string>)>;
using client_hello_callback = std::function<client_hello_action(const client_hello&)>;
```

| 名字 | 含义 |
|:--|:--|
| `role` | `context` 用于配置客户端还是服务器 |
| `trust_source` | `system` 加载 OpenSSL 默认信任路径；`application` 从空信任库开始 |
| `sni_policy` | 用于带 SNI 路由的服务器：`use_default` 提供默认证书，`reject` 使握手失败 |
| `pin_type` | 固定（pin）哪一项的哈希：叶证书的 DER 编码，或其 DER SubjectPublicKeyInfo |
| `sha256_digest` | 32 字节原始 SHA-256 值 |
| `verification_callback` | 按线上顺序接收对端的 DER 证书（叶证书在前）；返回 `true` 表示接受 |
| `client_hello_callback` | 检查服务器收到的 ClientHello 并决定如何处理 |

### `context`

```cpp
class context
{
public:
    explicit context(role mode = role::client, trust_source trust = trust_source::system);
    ~context();
    context(context&&) noexcept;
    context& operator=(context&&) noexcept;
    context(const context&) = delete;
    context& operator=(const context&) = delete;

    void load_verify_file(const std::string& pem_file);
    void load_verify_pem(std::string_view certificates);
    void set_verify_pin(pin_type type, sha256_digest digest);
    void set_verify_callback(verification_callback verifier);
    void insecure_skip_verify();
    bool verifies_peer() const noexcept;
    void use_certificate_chain(const std::string& certificate_chain_file, const std::string& private_key_file);
    void set_alpn_protocols(const std::vector<std::string>& protocols);
    void add_server_name(std::string name, const context& configuration);
    void set_server_name_policy(sni_policy missing, sni_policy unrecognized);
    void set_client_hello_callback(client_hello_callback callback);
};
```

TLS 配置：角色、信任、验证策略、证书、ALPN 和按服务器名路由。它与 `io_context` 反应器无关，一份配置可以同时服务
多个反应器上的流。

**冻结。** 当第一个流由它构造、它被注册为 SNI 目标、或被 ClientHello 回调选中时，context 即被冻结。此后所有
setter 都抛出 `std::logic_error`，即使这些流已经关闭也一样；要修改配置请新建一个 context。setter 与冻结在内部是
串行化的。移动或销毁 `context` 对象不能与对该对象的其他使用竞争；被移走的 context 的 setter 会抛出
`std::logic_error`，也不能再创建流。

**共享所有权。** 流共享其配置以及整张 SNI 表的所有权。流创建之后，`context` 对象可以被移动或销毁：证书、信任根和
回调会一直存活，直到最后一个使用它们的流或 context 消失。

#### 信任

使用 `trust_source::system`（默认）构造客户端 context 时，构造函数会加载 OpenSSL 默认信任路径，失败则抛出
`std::system_error`。`trust_source::application` 从没有任何受信任根的状态开始，从不加载默认路径，因此即使 OpenSSL
默认路径不可用，也能配置客户端。客户端默认验证证书链以及预期的 DNS 名或 IP 地址。

- `load_verify_file(pem_file)` 添加某个 PEM 文件中的根证书。
- `load_verify_pem(certificates)` 添加一个或多个以空白分隔的内存 `CERTIFICATE` PEM 块。它先解析整个输入再添加，并把
  证书复制到 context 中，因此调用返回后即可释放输入。空输入、格式错误或混入其他内容的输入抛出
  `std::invalid_argument`（OpenSSL 拒绝某个块时抛出 `std::system_error`）；重复的证书会被接受。

```cpp
pace::tls::context client(pace::tls::role::client, pace::tls::trust_source::application);
client.load_verify_pem(application_ca_bundle); // 根证书被复制；证书链仍会验证。
```

PACE 不会导入 Windows 证书库或 macOS 钥匙串。请把要信任的平台证书导出为 PEM 后传入，或提供 CA 文件。无论哪种信任
来源，名字不符、根不受信任和证书过期都是握手错误。

#### 客户端验证模式

下面每个 setter 都用另一种模式取代 CA 验证。它们只用于客户端 context（服务器 context 会抛出
`std::invalid_argument`）；模式不需要系统信任时，请使用 `trust_source::application`。

- `set_verify_pin(pin_type::leaf_certificate, digest)` 在对端叶证书 DER 编码的 SHA-256 等于 `digest` 时接受对端；
  `pin_type::subject_public_key_info` 则对叶证书的 DER SubjectPublicKeyInfo 求哈希。pin 匹配时，不受信任或自签名的
  叶证书也会被接受：pin 取代了证书链和有效期检查。
- `set_verify_callback(verifier)` 把对端未经验证的 DER 证书（叶证书在前）交给 `verifier`，由它决定是否信任该证书链，
  并可实现自己的 CA 和 pin 检查。返回 `false` 或抛出异常会使握手失败。证书只在调用期间借用。回调在流的反应器上同步
  执行；context 被多个反应器共享时会并发执行。空函数抛出 `std::invalid_argument`。
- `verifies_peer()` 返回上下文是否验证对端身份。
- `insecure_skip_verify()` 关闭证书和名字验证，仅用于测试和互通：连接是加密的，但对端未经认证。

向 `connect` 或 `handshake` 传入非空对端名时，pin 和回调模式仍会检查证书的 DNS 或 IP 身份；传入空的对端名则只依赖
pin 或回调。

```cpp
pace::tls::context client(pace::tls::role::client, pace::tls::trust_source::application);
client.set_verify_pin(pace::tls::pin_type::subject_public_key_info, expected_spki_sha256);
pace::tls::stream connection(io, client);
co_await connection.connect({"192.0.2.1", 443}, "", "relay.example.com");
```

#### 服务器证书

`use_certificate_chain(certificate_chain_file, private_key_file)` 加载一个 PEM 证书链（叶证书在前，然后是中间证书）
及其未加密的 PEM 私钥。加载是同步的，会先检查私钥与证书匹配再安装，因此私钥缺失或不匹配时，之前有效的证书对保持
不变。加密私钥会直接失败，不会提示输入口令。服务器提供这张证书，除非 SNI 路由或 ClientHello 回调选择了另一个
context。本 API 不请求客户端证书。

#### ALPN

`set_alpn_protocols(protocols)` 设置客户端要提供的协议，或服务器按偏好顺序接受的协议。每个标识为 1–255 字节，编码
后的列表最多 65535 字节，否则抛出 `std::invalid_argument`。服务器选择自己列表中第一个客户端也提供的协议；双方没有
交集时握手失败。空列表关闭 ALPN；不发送 ALPN 的对端可以完成握手，但不会选中任何协议。客户端在使用某个协议之前必须
检查 `selected_protocol()`（例如 `== "h2"`）；ALPN 本身并不实现该协议。

#### 按服务器名路由（SNI）

```cpp
pace::tls::context domain_a(pace::tls::role::server);
domain_a.use_certificate_chain("a-fullchain.pem", "a-key.pem");
domain_a.set_alpn_protocols({"http/1.1"});
pace::tls::context domain_b(pace::tls::role::server);
domain_b.use_certificate_chain("b-fullchain.pem", "b-key.pem");
domain_b.set_alpn_protocols({"http/1.1"});

pace::tls::context server(pace::tls::role::server);
server.use_certificate_chain("default-fullchain.pem", "default-key.pem");
server.set_alpn_protocols({"http/1.1"});
server.add_server_name("a.example", domain_a); // 冻结并持有 domain_a。
server.add_server_name("b.example", domain_b);
server.set_server_name_policy(pace::tls::sni_policy::use_default, pace::tls::sni_policy::reject);
// 缺少 SNI 时使用默认证书；未知 SNI 使本次握手失败。
```

`add_server_name(name, configuration)` 按域名或 `*.example.com` 这样的通配后缀为 ClientHello 选择
服务器 context，由它提供证书链和 ALPN。比较时忽略 ASCII 大小写和一个末尾点号。精确名称优先，随后匹配
最长通配后缀，且必须至少有一个下级标签。请使用 ASCII 标签（国际化域名使用 A-label）。IP 字面量、无效标签、
重复模式、客户端 context、自身和有独立 SNI 表的目标都会触发 `std::invalid_argument`。
`stream.server_name()` 返回客户端发送的名称，未发送时为空。

`set_server_name_policy(missing, unrecognized)` 分别决定没有 SNI 和名字未知时的处理方式，两者初始都是
`use_default`。对端名为 IP 地址的客户端不发送 SNI，按 `missing` 处理。格式错误的 SNI 会被拒绝。在 `use_default` 下，
客户端仍会用它请求的名字检查默认证书。选中的目标无法完成握手时，该连接失败，绝不会回退到默认证书。仅用于服务器
context。

选择在所属反应器的握手过程中同步进行。它只查询已冻结的表，握手期间从不修改共享的 context，也不加载文件。它同样适用
于隐式 TLS 和通过 STARTTLS 升级的 TCP 流。带 SNI 表的 context 会关闭会话缓存和会话票据（包括 TLS 1.3 票据），因为
OpenSSL 的 servername 回调在会话恢复之后才运行，会话恢复会绕过按连接的选择。

#### ClientHello 回调

`set_client_hello_callback(callback)` 安装一个服务器端回调，它对每个连接只在第一个 ClientHello 上运行一次，早于 SNI
和证书选择。它在反应器上同步执行；context 被多个反应器共享时会并发执行。返回的 `client_hello_action` 决定下一步；
抛出异常会中止握手。空函数或客户端 context 抛出 `std::invalid_argument`。带此回调的 context 会关闭会话恢复和票据，
使每个连接都重新选择证书。

```cpp
server.set_client_hello_callback(
    [](const pace::tls::client_hello& hello)
    {
        if (hello.server_name == "upstream.example.com")
        {
            return pace::tls::client_hello_action::handoff();
        }
        return pace::tls::client_hello_action::proceed();
    }
);
```

### `client_hello` 与 `client_hello_key_share`

```cpp
struct client_hello_key_share
{
    std::uint16_t group = 0;
    std::string_view key_exchange;
};

struct client_hello
{
    std::string_view server_name;
    std::vector<std::string_view> alpn_protocols;
    std::vector<std::uint16_t> supported_versions;
    std::vector<std::uint16_t> cipher_suites;
    std::vector<client_hello_key_share> key_shares;
    std::uint16_t legacy_version = 0;
    std::string_view session_id;
    std::string_view raw_message;
};
```

传给回调的已解析 ClientHello。各列表保持线上顺序和线上 ID。缺少 SNI、ALPN 或 supported_versions 扩展时，对应字段为
空。`raw_message` 是完整的握手消息，包含四字节的握手头；它可能跨越多个 TLS 记录，不含记录头。所有视图借用的内存
只在回调返回前有效。

### `client_hello_action`

```cpp
class client_hello_action
{
public:
    static client_hello_action proceed() noexcept;
    static client_hello_action select(const context& configuration);
    static client_hello_action reject() noexcept;
    static client_hello_action handoff() noexcept;
};
```

| 动作 | 效果 |
|:--|:--|
| `proceed()` | 按此 context 正常的 SNI 策略和证书继续 |
| `select(configuration)` | 用服务器 context `configuration`（被冻结并持有）提供证书和 ALPN。优先于 SNI 路由；握手失败会关闭连接 |
| `reject()` | 发送致命的握手告警 |
| `handoff()` | 在发送任何内容之前停下，以便 `handshake_with_handoff()` 交还传输层 |

以客户端 context 调用 `select` 会抛出 `std::invalid_argument`。

### `client_hello_handoff`

```cpp
template <class Transport>
struct client_hello_handoff
{
    Transport transport;
    std::string pre_read;
};
```

移交（handoff）的结果：原始的、仍然打开的传输层，以及到目前为止从中读到的全部字节（按线上顺序），包括构造函数的
`pre_read` 前缀和 ClientHello 之后多读的字节。先处理 `pre_read`，再从 `transport` 继续读取。

### `stream`

```cpp
class stream
{
public:
    stream(io_context& io, const tls::context& configuration);
    stream(tcp::stream transport, const tls::context& configuration);
    stream(tcp::stream transport, const tls::context& configuration, std::string_view pre_read);
    template <byte_stream Transport>
    requires(!std::same_as<Transport, tcp::stream>)
    stream(Transport transport, const tls::context& configuration, std::string_view pre_read = {});
    ~stream();
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    task<void> connect(tcp::endpoint endpoint, std::string peer_name);
    task<void> connect(tcp::endpoint endpoint, std::string peer_name, std::string server_name);
    task<void> handshake(std::string peer_name = {});
    task<void> handshake(std::string peer_name, std::string server_name);
    template <byte_stream Transport = tcp::stream>
    task<std::optional<client_hello_handoff<Transport>>> handshake_with_handoff();

    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();

    task<void> shutdown(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
    task<void> close_gracefully(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
    void close() noexcept;
    void set_no_delay(bool enabled = true);
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    [[nodiscard]] std::string selected_protocol() const;
};
```

在其拥有的传输层之上运行的、只能移动的 TLS 会话。构造会冻结配置。`tls::stream` 本身也是
[`pace::byte_stream`](../net/README.zh.md#byte_stream)，因此可以承载另一个 TLS 会话，也可以传给 `pace::write` 和
`pace::read_exact`。

#### 构造

| 构造函数 | 传输层 |
|:--|:--|
| `stream(io, configuration)` | `io` 上一个新的、未连接的 TCP 套接字；随后调用 `connect` |
| `stream(tcp_stream, configuration)` | 移入一个已接受或已连接的 TCP 流；随后调用 `handshake` |
| `stream(tcp_stream, configuration, pre_read)` | 同上，用于已从套接字读走部分 TLS 字节的情况 |
| `stream(transport, configuration, pre_read = {})` | 移入任何其他已连接的 [`pace::byte_stream`](#自定义传输层) |

传输层移入之后，不要再用它做明文 I/O。`pre_read` 用于协议探测或 STARTTLS 协商时已经读走的 TLS 字节：流在构造函数
返回前复制这些字节，并在从传输层读取之前按线上顺序重放它们。这段前缀可以包含完整的 ClientHello，也可以在某个记录
中间结束。

#### 握手

```cpp
task<void> connect(tcp::endpoint endpoint, std::string peer_name);
task<void> connect(tcp::endpoint endpoint, std::string peer_name, std::string server_name);
task<void> handshake(std::string peer_name = {});
task<void> handshake(std::string peer_name, std::string server_name);
```

`connect`（客户端，仅限基于 TCP 的流）把 TCP 套接字连接到数字地址 `endpoint` 并完成握手。`handshake` 只在已连接的
传输层上完成握手：客户端传入对端名，服务器不传。

`peer_name` 是证书中预期的身份，与地址无关：DNS 名会与证书中的 DNS 名比对，同时作为 SNI 发送；IP 地址会与证书中的
IP 地址比对，不发送 SNI。CA 验证要求 `peer_name` 非空。带 `server_name` 的重载单独指定作为 SNI 发送的 ASCII DNS 名，
`server_name` 为空时不发送 SNI。主机名请先用 [DNS 模块](../dns/README.zh.md)解析。

```cpp
pace::tls::context configuration; // 默认是进行验证的客户端。
pace::tls::stream connection(io, configuration);
co_await connection.connect({"192.0.2.1", 443}, "api.example.com");
```

对于 STARTTLS，先在 `tcp::stream` 上完成明文协商，再把它移入 `tls::stream`（已读走的 TLS 字节作为 `pre_read`），然后
客户端调用 `handshake(peer_name)`，服务器调用 `handshake()`：

```cpp
pace::tls::stream connection(co_await listener.accept(), server_configuration);
co_await connection.handshake();
```

握手在传输层就绪时挂起。握手失败或被取消都会关闭传输层。握手本身没有超时，请使用
[截止时间](../runtime/structured-concurrency.zh.md)或关闭流。

#### `handshake_with_handoff`

```cpp
template <byte_stream Transport = tcp::stream>
task<std::optional<client_hello_handoff<Transport>>> handshake_with_handoff();
```

支持 `client_hello_action::handoff()` 的服务器握手。TLS 握手完成时返回空的 optional。发生移交时，返回原始传输层和
到目前为止读到的全部字节，并使本流成为被移走的状态。`Transport` 默认为 `tcp::stream`；其他传输层请写出构造时传入的
类型。在客户端 context 上，或 `Transport` 类型不符时，抛出 `std::logic_error`。在 `handshake()` 和 `tls::accept()`
中，移交请求则会关闭传输层并抛出协议错误。只要 ClientHello 回调还可能要求移交，读到的数据最多捕获 1 MiB；超过则
握手失败。

```cpp
pace::tls::stream session(co_await listener.accept(), server);
if (auto handoff = co_await session.handshake_with_handoff())
{
    // 先按线上顺序处理 pre_read，再从传输层继续读取。
    co_await route_to_upstream(std::move(handoff->transport), std::move(handoff->pre_read));
}
else
{
    co_await handle_https(session);
}
```

#### 读取与写入

```cpp
task<std::size_t> read_some(std::span<std::byte> buffer);
task<void> write_all(std::span<const std::byte> bytes);
```

握手成功后才可使用（之前调用抛出 `std::logic_error`）。`read_some` 返回解密后的字节，可能少于请求的数量。缓冲区
非空时，`0` 表示对端发送了经过验证的 `close_notify`；没有该告警的传输层 EOF 属于协议错误，因此被截断的 TLS 流量
不会被当作正常结束。缓冲区为空时不读取，直接返回 `0`。`write_all` 加密并发送整个 span，处理部分写入，在密文交给
传输层后完成。缓冲区在操作完成前一直被借用。文本经过
[`pace::as_bytes` 和 `pace::as_writable_bytes`](../net/README.zh.md#as_bytesas_writable_bytes-与-as_text)，通用的
[`pace::write` 和 `pace::read_exact`](../net/README.zh.md#函数) 也可用于 `tls::stream`：

```cpp
co_await connection.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: api.example.com\r\n\r\n"));
std::array<char, 4096> buffer{};
const auto count = co_await connection.read_some(pace::as_writable_bytes(buffer));
```

#### 关闭

```cpp
task<void> shutdown(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
task<void> close_gracefully(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
void close() noexcept;
```

`shutdown` 发送 `close_notify`，等待对端的 `close_notify`，然后关闭传输层。`close_gracefully` 是同一个操作，只是沿用
`tcp::stream` 的名字。它要求握手已完成（否则抛出 `std::logic_error`；要放弃一个从未完成握手的连接，请用 `close()`）。

- 一个可取消的反应器定时器约束整个操作；达到 `timeout` 时正常关闭，但不保证对端收到任何内容。TLS 错误或取消会关闭
  传输层并传播。
- 使用 TCP 的 TLS 流在关闭期间遇到套接字 I/O 失败时，通过 `std::system_error` 传播套接字错误码。
- `timeout` 不为正数时，在 TCP 传输层上尝试一次，其他传输层则立即关闭。
- 对于自定义传输层，如果它有 `shutdown(std::chrono::milliseconds) -> task<void>` 成员，会在 `close()` 之前调用。
  QUIC 风格的传输层（带 `finish_write()` 的）用 `shutdown_write()` 发送 FIN，并等待对端的 FIN。其他传输层直接关闭。
- 关闭期间不能有其他 TLS 操作。关闭结束后定时器立即移除。

```cpp
task<void> shutdown_write();
```

`shutdown_write` 半关闭 TLS 会话：它发送 `close_notify`，在告警交给传输层后完成，不等待对端的 `close_notify`。此后
对端的 `read_some` 返回 `0`，而本端的 `read_some` 继续返回对端的数据，直到对端自己的 `close_notify` 到达（随后返回
`0`）。之后再写会抛出 `std::system_error` 并关闭传输层。`shutdown_write` 要求握手已完成且写方向空闲。
TLS 失败时抛出错误码为 `protocol_error` 的 `std::system_error` 并关闭传输层。半关闭成功后传输层保持打开，
读到结尾后调用 `close()` 或让流析构。

```cpp
co_await connection.write_all(pace::as_bytes(request));
co_await connection.shutdown_write(); // close_notify：请求已经完整
std::string reply;
std::array<char, 4096> buffer{};
while (const auto count = co_await connection.read_some(pace::as_writable_bytes(buffer)))
{
    reply.append(buffer.data(), count);
}
connection.close();
```

`close()` 立即关闭或复位传输层并取消等待；它不发送 `close_notify`，也不等待。挂起的操作随后以错误结束，因此在它们
结束之前保持 `stream` 存活。析构函数也会立即关闭。

#### 访问器

| 成员 | 结果 |
|:--|:--|
| `context()` | 传输层的反应器；被移动后的流返回它原先所属的反应器 |
| `is_open()` | 传输层是否打开；不表示握手是否成功。被移走的流返回 `false` |
| `selected_protocol()` | 协商出的 ALPN 协议的自有副本，或空字符串 |
| `set_no_delay(enabled)` | 在 TCP 传输层上设置 `TCP_NODELAY`；其他传输层抛出 `std::logic_error` |

移动之后，源对象只支持析构、赋值、`close()` 和 `is_open()`；其他成员抛出 `std::logic_error`（且不能调用
`context()`）。

### 自定义传输层

```cpp
template <byte_stream Transport>
requires(!std::same_as<Transport, tcp::stream>)
stream(Transport transport, const tls::context& configuration, std::string_view pre_read = {});
```

`tls::stream` 可以运行在任何满足 [`pace::byte_stream`](../net/README.zh.md#byte_stream) 的已连接、有序、双向字节流
之上：双向的 `quic::stream`、另一个 `tls::stream`（嵌套 TLS），或应用自己的适配器。流拥有传给它的传输层。在该概念的
契约之外还要求：

- `context()` 返回反应器；传输层在整个生命周期内都留在该反应器上。
- `read_some` 只在 EOF 时返回 `0`；`write_all` 在接受全部字节后才完成。
- `close()` 必须以 `operation_canceled` 取消未完成的操作。TLS 放弃传输层时调用它。
- 可选：`is_open() const noexcept` 让 TLS 能感知传输层已关闭。
- 可选：TLS 会话关闭时，`shutdown(std::chrono::milliseconds) -> task<void>` 成员会在 `close()` 之前执行；带
  `finish_write()` 的传输层（QUIC）则改为调用 `shutdown_write()`，并一直读到对端的 FIN。
- 串行化 I/O 的适配器可以声明
  返回 `false` 的 `bool supports_concurrent_io() const noexcept`。

```cpp
auto bytes = co_await quic_connection.open_stream(pace::quic::stream_type::bidirectional);
pace::tls::stream inner(std::move(bytes), tls_configuration);
co_await inner.handshake("relay.example.com");
```

在 TLS 流的整个生命周期内，保持 QUIC 传输层的父连接存活。密文经由有界的 64 KiB 缓冲区传递。这类传输层上的服务器
不发送 TLS 1.3 会话票据，使有界的传输层在握手后即可传输应用数据。`connect()` 和 `set_no_delay()` 需要 TCP 传输层，
PACE 基于 TLS 的 HTTP/2 驱动也需要。嵌套 TLS 中，每个会话依次处理记录。

头文件中的 `tls_transport` 和 `tls_transport_model` 是该构造函数背后的类型擦除实现，不属于 API，也不由
`import pace.tls;` 导出。

## 函数

### `connect`

```cpp
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
```

在运行上下文连接到数值端点并验证 `expected_name`。默认使用系统信任库。传入 `{.tls = &configuration}` 选择自定义 CA、验证策略和 ALPN。配置借用到任务完成，返回的流共享其内部状态。超时覆盖 TCP 连接和握手。

### `exchange` 与 `async_exchange`

```cpp
task<std::string> async_exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                                 std::size_t reply_size, client_options options = {});
std::string exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                     std::size_t reply_size, client_options options = {});
```

在同一总预算内完成握手、写出请求、读满 `reply_size` 字节并关闭。应答上限 `max_reply_size` 默认为 1 MiB，在连接前检查。阻塞形式默认使用 30 秒预算。

### `accept`

```cpp
task<stream> accept(tcp::stream transport, const context& configuration);
```

把一个已接受的 TCP 流（由任务拥有）包装成服务器流并完成握手。`configuration` 在任务完成前被借用。

## 错误

| 情形 | 异常 |
|:--|:--|
| 握手失败、证书或名字不符、非正常 EOF、OpenSSL 错误、`shutdown_write` 之后再写 | `std::system_error`，错误码 `std::errc::protocol_error`，附 OpenSSL 诊断文本 |
| 加载默认信任路径、信任文件或证书失败 | `std::system_error`（`protocol_error`） |
| `connect` 中的 TCP 连接失败 | TCP 的 `std::system_error`，原样传播 |
| 参数无效：路径为空、PEM 错误、ALPN 列表错误、SNI 名无效、回调为空、CA 客户端没有对端名、服务器握手传入了对端名 | `std::invalid_argument` |
| 在服务器 context 上设置验证模式；在客户端 context 上设置 SNI 或 ClientHello | `std::invalid_argument` |
| 在已冻结或被移走的 context 上调用 setter | `std::logic_error` |
| 同一方向启动重叠操作，或与独占操作重叠 | `std::logic_error`；正在进行的操作不受影响 |
| 握手前读、写、`shutdown_write` 或关闭；第二次握手；在非 TCP 流上或以服务器 context `connect`；在非 TCP 流上 `set_no_delay`；移交用法错误；被移走的流 | `std::logic_error` |
| 在传输层所属上下文之外执行操作 | `std::logic_error` |
| 上下文停止、流被关闭、任务被取消 | `std::system_error`（`operation_canceled`） |
| 等待方任务的截止时间到期 | `std::system_error`（`timed_out`） |
| 在已关闭的传输层上操作 | `std::system_error`（`bad_file_descriptor`） |

TLS 协议或传输故障会关闭流。请在连接自己的任务里捕获该连接的错误。

## 线程与并发

- 所有流操作都在拥有传输层的反应器上执行。`close()` 和析构也必须在那里执行，或在它未运行时执行。
- 握手完成后，若底层传输支持全双工，`tls::stream` 和 `native_stream` 可以同时挂起一个 `read_some` 和
  一个 `write_all` 或 `shutdown_write`。同一方向的重叠操作抛出 `std::logic_error`。握手和完整关闭需要独占流。
- 在运行中的反应器上，取消正在等待密文的读操作后仍可写入。取消写操作可能留下不完整的 TLS 记录，因此会关闭传输层。
- `pace::relay` 在已握手的流上算作一个操作。它在内部协调双向读写，并在另一端的输入到达 EOF 时发送 `close_notify`。如果自定义传输声明 `supports_concurrent_io() == false`，relay 会在转发前以 `operation_not_supported` 拒绝该传输。
- 一个 `context` 可以同时被多个反应器上的流使用，此时其验证回调和 ClientHello 回调会并发执行，必须是线程安全的。
  请在第一个流创建之前，在一个线程上完成配置。

## 生命周期与所有权

- 流拥有其传输层，并共享其配置的所有权。流创建之后，`context` 对象本身可以销毁，但借用它的 `tls::connect` 或
  `tls::accept` 任务仍在运行时除外。
- 在每个操作完成之前，保持流的地址不变、其反应器存活、缓冲区有效。只在空闲时移动流。
- `pre_read` 由构造函数复制。ClientHello 视图和验证回调收到的证书只在回调期间有效。
- 移交会把传输层及其字节交给调用方，并使流成为被移走的状态。

## 限制与默认值

| 项目 | 默认值或上限 |
|:--|:--|
| `context` 角色 / 信任来源 | `client` / `system` |
| 客户端验证 | CA 证书链加 DNS 名或 IP |
| 协议版本 | TLS 1.2 和 1.3 |
| SNI 策略 | 缺失和未知均为 `use_default` |
| ALPN 标识长度 / 编码后列表 | 1–255 字节 / 最多 65535 字节 |
| SNI 名长度 | 最多 253 字节，每个标签最多 63 字节 |
| `shutdown` / `close_gracefully` 超时 | 100 ms |
| ClientHello 决定之前的移交读取捕获 | 1 MiB |
| 带缓冲的记录读写所用的密文缓冲区 | 每个方向 64 KiB |
| 全双工传输上完成握手后的并发操作 | 一读一写 |
| 握手超时 | 无；请使用截止时间 |

## 参见

- [网络](../net/README.zh.md)、[TCP](../net/tcp.zh.md)、[DNS](../dns/README.zh.md)
- [QUIC](../quic/README.zh.md)、[WebSocket](../websocket/README.zh.md)、[HTTP/1](../http1/README.zh.md)、
  [HTTP/2](../http2/README.zh.md)
- 截止时间见[结构化并发](../runtime/structured-concurrency.zh.md)
- 教程：[TLS 与 DNS](../../tutorial/10-tls-and-dns.zh.md)
- 指南：[HTTP 实践](../../guides/http-recipes.zh.md)
- OpenSSL：[SNI 回调约定](https://docs.openssl.org/3.0/man3/SSL_CTX_set_tlsext_servername_callback/)

## 代理连接

调用 `tls::connect(endpoint, peer_name, options)` 时可传入 `{.proxy = chain}`。握手按 `peer_name` 验证源站，可通过 `chain.trust` 单独设置 HTTPS 代理的信任配置。 [代理选项](../proxy/README.zh.md)
