# TLS 完整握手与信任库初始化

2026-11-29，Apple M6，macOS 27.2.1 arm64，Apple Clang 21.0.0。单线程在同一进程中运行客户端和服务端，通过内存传递 TLS 记录。每轮预热 20 次，再计时 700 次完整握手。七轮用固定随机种子 117 打乱实现与模式的顺序。下表取每秒完成握手数的中位数。[逐轮数据](handshakes.csv) · [握手探针](../../tls_memory.cpp)

| 实现 | TLS 1.2 / X25519 | TLS 1.3 / X25519 | TLS 1.3 / X25519MLKEM768 |
|---|---:|---:|---:|
| PACE + OpenSSL 3.5.7 | 6,422 | 5,614 | 4,173 |
| OpenSSL 3.5.7 libssl | 6,092 | 5,475 | 4,427 |
| PACE + AWS-LC 5.12.0 | 9,659 | 8,236 | 6,404 |
| rustls 0.23.46 / aws-lc-rs 1.18.2，关闭 ECH GREASE | 9,769 | **8,982** | 7,618 |
| rustls，开启 ECH GREASE | 不适用 | **7,181**（AES） / **7,435**（ChaCha） | 6,072 |

rustls 的 TLS 1.3 / X25519 两个单元格来自后续原生 Rust API 补测，取十二轮中位数。该列的 GREASE 数字分别固定两种 AEAD。原始混合组列使用 rustls-ffi，从支持的 HPKE 套件中选取配置。相同 GREASE 配置的跨实现比较见下方配对实验。[原生 API 补测数据](rustls-native.csv)

各组都使用同一份 P-256 证书、预加载的测试根、主机名验证和 AES-128-GCM。禁用证书压缩，逐次检查握手未恢复，以及实际协商的套件和密钥交换组。计时包括会话创建、客户端与服务端的密码运算、证书链验证、记录编解码和销毁。真实 TCP 回环上的连接与批量传输有单独的历史基准。[回环基准](../native-tls-2026-11-29/README.md)

### OpenSSL 的构建与调用成本

原 xmake 安装的 macOS OpenSSL 3.5.7 在 `openssl version -f` 中没有任何 `-O` 标志。保持 PACE 对象文件、架构、OpenSSL 版本及配置相同，只重新链接显式使用 `-O3` 的包。这个独立实验用五轮、每轮 350 次握手，PACE 构建启用了 zlib。libssl 的两个探针各自链接对应包的 libssl 和 libcrypto。[编译选项对照](package.csv)

| 只更换 OpenSSL 包 | TLS 1.2 / X25519 | TLS 1.3 / X25519 | TLS 1.3 / 混合组 |
|---|---:|---:|---:|
| PACE，原包 → 优化包 | 1,989 → 5,803 | 1,562 → 4,372 | 1,019 → 3,376 |
| libssl，原包 → 优化包 | 1,985 → 5,940 | 1,866 → 5,308 | 1,235 → 4,318 |

在最终对照中，`pre-opt` 与 `post-opt` 都链接优化后的 OpenSSL，`pre-aws` 与 `post-aws` 都链接 AWS-LC。前后版本分别执行相同的 PACE 握手策略。OpenSSL 上的三个中位数从 6,042 / 4,649 / 3,590 提高到 6,422 / 5,614 / 4,173。AWS-LC 上从 9,171 / 7,764 / 6,015 提高到 9,659 / 8,236 / 6,404。[逐轮数据](handshakes.csv)

OpenSSL 的 CPU 采样在 HKDF 的 EVP 包装、方法查找和参数设置中都观察到了开销。PACE 现在直接通过 EVP_KDF 一次传入 HKDF-Expand 的参数，按当前库上下文和属性查询选择提供者。TLS 1.3 复用无 PSK 握手中由公开常量计算的盐，仅在需要票据时派生恢复密钥。TLS 1.2 和 1.3 在一次握手内复用已解析的叶证书，证书链验证和握手签名验证仍分别执行。[密码后端](../../../src/crypto/provider.cpp) · [证书验证](../../../src/crypto/certificates.cpp)

下表通过 PACE 的同一密码 API 独立计时，单位为 µs/次，取五轮中位数。密钥交换包含双方生成、协商并核对共享秘密。签名验证包含对传入 DER 叶证书的解析，证书链验证包含主机名检查。各行独立运行，不能直接相加得到握手总时间。[原始计时](operations.csv) · [操作探针](../../tls_provider_cost.cpp)

| 操作 | OpenSSL 3.5.7，优化构建 | AWS-LC 5.12.0 |
|---|---:|---:|
| X25519 交换 | 49.440 | 29.623 |
| X25519MLKEM768 交换 | 88.264 | 49.279 |
| P-256 签名 | 10.029 | 9.116 |
| P-256 签名验证 | 37.635 | 27.435 |
| 验证证书链和主机名 | 40.059 | 28.580 |
| HKDF-Expand，SHA-256，32 字节输出 | 0.549 | 0.154 |

### rustls 对照

PACE 的普通 TLS 1.3 客户端默认发送 ECH GREASE，每次生成新的 X25519 公钥并填充模拟密文。原对照中 rustls 的混合组数字使用其默认配置，关闭了 ECH GREASE。在本次实验中，仅在 rustls 开启 GREASE，就使混合握手中位数从 7,618 降至 6,072。七轮开启后的范围是 4,365–6,442，PACE 为 6,392–6,411。rustls 的 CPU 采样包含其 HPKE 封装路径。两者的 GREASE 实现和可选套件均影响这项比较。rustls 通过 rustls-ffi 0.15.7 调用，这个接口无法限定单个密钥交换组，纯 X25519 的空项已由下面的原生 API 实验补齐。两套实现的证书验证器、记录层、FFI 边界和内置密码库版本也不同。[逐轮数据](handshakes.csv) · [PACE GREASE 实现](../../../src/tls/ech.cpp)

### 原生 Rust API 补测与配对比较

两端将 TLS 版本固定为 1.3，记录套件固定为 AES-128-GCM，每个 ClientHello 只提供一个指定组的 key share。开启 ECH GREASE 时，两端均使用 X25519 / HKDF-SHA256。下表的 AES 和 ChaCha 仅指 ECH 扩展中的 AEAD。每次握手检查协商结果；驱动还解析每次进程启动后的首个 ClientHello，验证单一 key share 和实际发出的 ECH 扩展。[探针与复现步骤](../../rustls_native/README.md)

同一台 Apple M6，rustc 1.91.1，rustls 0.23.46，aws-lc-rs 1.18.2。每个进程预热 20 次，再测 2,400 次完整握手。每种模式跑十二轮，在同轮相邻位置测三种构建，轮换顺序。吞吐取各自中位数，最后一列先逐轮计算 PACE 5.12.0 相对 rustls 的百分比，再取中位数。[216 条原始记录与分段计时](rustls-native.csv)

| 密钥交换组 | ECH GREASE | PACE + AWS-LC 5.12.0 | rustls 原生 | PACE 链接 rustls 的密码库 | PACE 5.12.0 配对差异 |
|---|---|---:|---:|---:|---:|
| X25519 | 关 | 8,454 | 8,982 | 8,918 | −5.1% |
| X25519 | AES-128-GCM | 8,177 | 7,181 | 8,153 | +10.1% |
| X25519 | ChaCha20-Poly1305 | 8,179 | 7,435 | 8,029 | +10.9% |
| X25519MLKEM768 | 关 | 6,909 | 7,571 | 7,098 | −8.9% |
| X25519MLKEM768 | AES-128-GCM | 6,559 | 6,379 | 6,551 | +2.7% |
| X25519MLKEM768 | ChaCha20-Poly1305 | 6,469 | 6,397 | 6,543 | +3.0% |

- **开启 GREASE 的 ClientHello。** PACE 5.12.0 在两种组、两种 AEAD 上的客户端首阶段均快约 17–18 µs。rustls 在 `EchGreaseConfig::grease_ext` 中建立 HPKE 发送方上下文并编码模拟内层 ClientHello，随后填充随机负载。PACE 生成新 X25519 公钥，并按长度填充随机负载。开启相同套件仍会产生不同长度的报文。例如，混合组下 PACE 的客户端首批记录为 2,872 字节，rustls 为 1,814 字节。这里测量的是内存握手，未计入这些额外字节在真实网络上的成本。
- **关闭 GREASE 的客户端收尾。** PACE 处理服务端响应直到发出客户端 Finished，在 X25519 下多用 6.7 µs，在混合组下多用 10.8 µs。同期服务端生成响应的差异为 0.5 和 2.8 µs。均为同轮耗时差的中位数。
- **同一密码库控制组。** rustls 的 aws-lc-sys 0.46.0 内置 AWS-LC 5.11.0。第三个探针直接链接 Cargo 编译出的同一份带符号前缀的静态归档。关闭 GREASE 时，PACE 的配对吞吐差距收窄至 X25519 的 1.9% 和混合组的 6.4%。这个对照同时控制了 AWS-LC 版本与构建选项。对于开启 GREASE 的混合组，PACE 常规构建的中位优势约 3%，轮间有波动。

为定位客户端收尾耗时，又在独立的诊断构建上运行六轮，每轮 1,400 次，计时真实验证器。关闭 GREASE 时，PACE 5.12.0 相对 rustls 的**叶证书解析、链和主机名验证**在 X25519 和混合组上分别多用 **5.8 和 6.0 µs**；CertificateVerify 签名验证分别少用 **0.65 和 0.60 µs**。链接同一份密码库后，证书链与主机名验证的差值仍为 **5.7 和 6.1 µs**。这将经典组的主要差距定位到 PACE 的 X.509 验证路径。混合组的客户端收尾还有其余开销，这次计时未进一步区分密钥交换、转录哈希和记录处理。[验证器逐轮计时](rustls-verification.csv)

### X.509 分项与混合组客户端收尾

在同一台 M6 上交错运行 PACE 优化前、优化后和原生 Rust API 的 rustls 0.23.46。两份 PACE 都链接同一份 AWS-LC 5.12.0，rustls 使用 aws-lc-rs 1.18.2 自带的 AWS-LC 5.11.0。双方都验证同一张 P-256 叶证书、同一个根和 DNS 名。下表是十二轮无插桩的单线程内存完整握手，每轮每配置 2,400 次。绝对吞吐单位为握手/秒，各列取中位数。百分比先做同轮配对再取中位数。[逐轮吞吐和阶段耗时](x509-handshakes.csv)

| 组 | ECH GREASE | PACE 优化前 | PACE 优化后 | rustls | PACE 增幅 | 优化后相对 rustls |
|---|---|---:|---:|---:|---:|---:|
| X25519 | 关闭 | 8,589 | 9,166 | 8,887 | +6.9% | +3.1% |
| X25519 | AES-128-GCM | 8,014 | 8,516 | 7,320 | +6.4% | +16.4% |
| X25519 | ChaCha20-Poly1305 | 7,981 | 8,507 | 7,289 | +6.7% | +16.3% |
| X25519MLKEM768 | 关闭 | 6,903 | 7,568 | 7,323 | +10.0% | +3.3% |
| X25519MLKEM768 | AES-128-GCM | 6,401 | 7,095 | 6,220 | +11.4% | +14.6% |
| X25519MLKEM768 | ChaCha20-Poly1305 | 6,374 | 7,084 | 6,219 | +11.3% | +13.9% |

混合组关闭 GREASE 时，PACE 客户端收到服务端响应到发出 Finished 的耗时从 **82.76 降至 73.30 µs**，rustls 为 **74.42 µs**。该组优化后相对 rustls 的同轮吞吐差四分位区间为 **+2.9% 至 +4.0%**。额外用 Cargo 生成的同一份 AWS-LC 5.11.0 静态归档链接两份 PACE，六轮各 1,400 次，关闭 GREASE 时优化后的 X25519 和混合组相对 rustls 分别为 **+3.2%** 和 **+3.4%**。[相同密码库对照](x509-same-crypto.csv)

独立诊断构建在真实验证路径计时，六轮各 1,400 次。叶证书、链和主机名三项在每条记录上互斥。签发者验签属于链验证，X25519 和解封装属于密钥交换。rustls 委托原生 WebPKI 检查整条链和名称，表中破折号表示未单独计时。各列独立取中位数。[分项原始记录](x509-breakdown.csv)

| 混合组，关闭 GREASE，µs/握手 | PACE 优化前 | PACE 优化后 | rustls |
|---|---:|---:|---:|
| X.509 合计 | 29.68 | 24.52 | 23.47 |
| 　叶证书解析或缓存查找 | 3.04 | 0.02 | — |
| 　链验证 | 26.09 | 23.87 | — |
| 　　其中签发者验签 | 23.03 | 23.20 | — |
| 　主机名参数设置及匹配 | 0.55 | 0.63 | — |
| TLS CertificateVerify 验签 | 24.52 | 24.62 | 24.81 |
| 客户端密钥交换 | 17.51 | 17.57 | 17.50 |
| 　其中 X25519 | 10.46 | 10.50 | — |
| 　其中 ML-KEM 解封装 | 6.85 | 6.89 | — |
| 维护和读取握手记录哈希 | 4.66 | 1.38 | 1.33 |

叶证书、链和主机名分别占 PACE 优化前 X.509 时间的 **10.3%、87.9%、1.8%**，优化后占 **0.1%、97.3%、2.6%**。AWS-LC 每线程保留一张空闲的已解码叶证书，DER 上限为 16 KiB，按完整字节匹配后将对象独占移交给本次握手。每次仍创建验证上下文并依当前信任根、用途、时间、主机名、对端中间证书及随附 OCSP 执行验证。OpenSSL 继续在当前库上下文解析叶证书。剩余链验证中，签发者验签约占 **97%**。[X.509 实现](../../../src/crypto/certificates.cpp)

混合组的 ClientHello 和 ServerHello 都携带较长的 key share。原实现每到 CertificateVerify、Finished 或密钥派生就重新哈希累计的握手消息。现在从最终 ServerHello 开始增量更新，每个检查点取哈希状态快照。此前仍保留 ECH、HelloRetryRequest 和 PSK binder 所需的消息字节。混合组收尾的这一项节省 **3.28 µs**，而优化前两边完成整次客户端密钥交换的差值仅 **0.01 µs**。[握手实现](../../../src/tls/handshake.cpp) · [RFC 8446 §4.4.1](https://www.rfc-editor.org/rfc/rfc8446.html#section-4.4.1)

交替使用两套已配置的有效身份与根，每次都需要重新解析叶证书。六轮各 1,400 次，混合组关闭 GREASE 时，PACE 优化前后整段 X.509 分别为 **30.14 / 29.92 µs**，优化后叶解析为 **3.11 µs**。rustls 的 X.509 为 **23.64 µs**，比 PACE 少 **6.28 µs**。未插桩的客户端收尾分别为 **79.33 µs**（PACE）和 **74.05 µs**（rustls）。无插桩吞吐增幅为 **+4.1%**，相对 rustls 为 **-1.5%**。这个场景保留增量哈希收益，也显示了重复访问同一证书对总收益的影响。[轮换证书吞吐](x509-rotating.csv) · [轮换证书分项](x509-rotating-breakdown.csv) · [复现步骤](../../rustls_native/README.md)

### 默认信任库

七次启动独立进程，各测一次默认客户端冷启动，再分别构造 10,000 个默认客户端和 10,000 个显式共享相同信任库的客户端。各进程均值的中位数为冷启动 **33.83 ms**、预热后的默认客户端 **0.127 µs**、显式复用 **0.124 µs**。这些数字仅计时构造客户端会话。系统根快照的初始化成本由进程内首次使用者承担。[逐进程数据](trust.csv)

### 复现

从仓库根目录运行。将 `--crypto` 改为 `aws-lc` 可重复 PACE 的另一组测量。每次运行 `trust` 使用新的进程。

```sh
xmake f -m release --native_tls=y --crypto=openssl --certificate_compression=none --protocol_benchmarks=y -y
xmake build pace_tls_memory_bench
xmake build pace_tls_provider_bench
xmake run pace_tls_memory_bench 12 700
xmake run pace_tls_memory_bench x 700
xmake run pace_tls_memory_bench hybrid 700
xmake run pace_tls_memory_bench trust 10000
xmake run pace_tls_provider_bench
```

外部实现使用同一份 C++20 探针和编译器优化选项。`OPENSSL_PREFIX` 和 `RUSTLS_PREFIX` 指向各自的安装目录，运行动态链接的 rustls 探针时须能找到对应的动态库。rustls 的 `12` 和 `hybrid` 模式会检查实际协商结果。

```sh
c++ -std=c++20 -O3 -DPACE_BENCH_LIBSSL -I"$OPENSSL_PREFIX/include" benchmarks/tls_memory.cpp \
    "$OPENSSL_PREFIX/lib/libssl.a" "$OPENSSL_PREFIX/lib/libcrypto.a" -o /tmp/libssl-memory
c++ -std=c++20 -O3 -I"$RUSTLS_PREFIX/include" benchmarks/tls_memory.cpp \
    -L"$RUSTLS_PREFIX/lib" -lrustls -o /tmp/rustls-memory
/tmp/libssl-memory hybrid 700
PACE_BENCH_NO_ECH_GREASE=1 /tmp/rustls-memory hybrid 700
/tmp/rustls-memory hybrid 700
```
