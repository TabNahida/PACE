# 配对测量 TLS 1.3 完整握手

从仓库根目录运行。两个探针均启用证书链、主机名及 CertificateVerify 验证，使用相同的 P-256 证书、预加载的测试根、AES-128-GCM 记录套件。每次新建客户端和服务端并在内存中交换记录，双方只允许 TLS 1.3 和一个密钥交换组。禁用票据、恢复和证书压缩。

rustls 使用 Rust 原生 `CryptoProvider::kx_groups` 固定组，通过 `EchGreaseConfig` 选择 X25519 / HKDF-SHA256 及指定 AEAD。占位接收方公钥在配置阶段生成。PACE 按正常握手路径运行，[基准补丁](grease.patch) 在临时副本上控制是否发出 ECH GREASE，以及它的 AEAD 标识。这两个设置只用于生成对照探针。

每次握手均核对完整握手、TLS 版本、套件和协商组。每次启动探针还导出一个预热 ClientHello，由驱动独立解析，核对单一 key share，以及 ECH 扩展的存在性、KDF、AEAD 和封装公钥长度。计时列使用 µs/握手，吞吐量为完整握手/秒。每轮把同一配置的两个或三个实现放在相邻位置，轮换先后顺序。三实现模式每六轮遍历所有排列。

| 阶段列 | 计时边界 |
|---|---|
| `client_hello_us` | 创建双方会话，直至客户端生成可发送的 ClientHello |
| `server_flight_us` | 服务端处理 ClientHello，直至产生包含 Finished 的响应 |
| `client_finish_us` | 客户端处理响应、验证证书和签名，直至产生客户端 Finished |
| `server_finish_and_drop_us` | 服务端处理 Finished、检查协商结果、销毁会话及临时缓冲区 |

### 构建和运行

需要 Rust、C++20 编译器和已构建的 AWS-LC。以下命令将产物放入忽略版本控制的 build 目录。若使用安装树，`AWSLC_INCLUDE` 指向其 include 目录，`AWSLC_CRYPTO` 指向对应的 libcrypto.a。

```sh
bench=benchmarks/rustls_native
out="$PWD/build/rustls-comparison"
mkdir -p "$out"
export CARGO_TARGET_DIR="$out/cargo"
cargo build --release --locked --manifest-path "$bench/Cargo.toml"
cp "$CARGO_TARGET_DIR/release/pace-rustls-handshake-bench" "$out/rustls"
python3 "$bench/build_pace.py" "$AWSLC_INCLUDE" "$AWSLC_CRYPTO" "$out/pace"
python3 "$bench/run.py" "$out/pace" "$out/rustls" "$out/paired.csv"
```

可增加第三组，使 PACE 和 rustls 链接**同一份** aws-lc-sys 静态库。本次实验使用新建的 Cargo 构建目录，其中只有一份匹配的归档。使用 Cargo 生成的 include 目录，以匹配库内的符号前缀。

```sh
archive=$(find "$CARGO_TARGET_DIR/release/build" -name 'libaws_lc_*_crypto.a' -print -quit)
python3 "$bench/build_pace.py" "$(dirname "$archive")/include" "$archive" "$out/pace-same"
python3 "$bench/run.py" "$out/pace" "$out/rustls" "$out/paired.csv" --pace-same-crypto "$out/pace-same"
```

### 验证器独立计时

第二次实验在真实握手中测量证书解析、链和主机名验证，以及 TLS 1.3 CertificateVerify 签名验证。rustls 的计时器原样转交 WebPKI 的验证结果。PACE 的计时器包围对应的叶证书解析、验证及验签函数。预热后清零计数器。主吞吐表使用没有这些计时器的二进制。[rustls 计时器](src/timing.rs) · [PACE 计时位置](instrument.py)

```sh
cargo build --release --locked --manifest-path "$bench/Cargo.toml" --features verification-timing
python3 "$bench/build_pace.py" "$AWSLC_INCLUDE" "$AWSLC_CRYPTO" "$out/pace-timed" --verification-timing
python3 "$bench/build_pace.py" "$(dirname "$archive")/include" "$archive" "$out/pace-same-timed" --verification-timing
python3 "$bench/run.py" "$out/pace-timed" "$CARGO_TARGET_DIR/release/pace-rustls-handshake-bench" \
    "$out/verification.csv" --pace-same-crypto "$out/pace-same-timed" --verification-timing --rounds 6 --count 1400
```

### X.509 与客户端收尾分项

`--source-root` 可指定含 `src/`、`include/` 的优化前代码树。两次构建共用当前探针、编译选项、AWS-LC 归档和证书。本次实验的基线可从当前结果对应的源码副本恢复。将 `src/`、`include/` 复制到空目录 `$PACE_BEFORE`，然后在该目录运行 `patch -p1`，从标准输入读取[基线补丁](../results/tls-handshake-2026-11-29/x509-before.patch)。下面的 `AWSLC_BUILD` 是生成 `AWSLC_CRYPTO` 的 CMake/Ninja 构建目录。细分计时需要保留 AWS-LC 5.12.0 源码和构建目录。驱动从 Ninja 读取原编译命令，在临时目录重编译 `x509_vfy.c`，将计时器放在校验器原有的身份检查和签发者验签调用两侧。

```sh
python3 "$bench/build_pace.py" "$AWSLC_INCLUDE" "$AWSLC_CRYPTO" "$out/before" --source-root "$PACE_BEFORE"
python3 "$bench/run.py" "$out/pace" "$out/rustls" "$out/handshakes.csv" --pace-before "$out/before"
cargo build --release --locked --manifest-path "$bench/Cargo.toml" --features finish-timing
python3 "$bench/build_pace.py" "$AWSLC_INCLUDE" "$AWSLC_CRYPTO" "$out/after-detail" --detail "$AWSLC_BUILD"
python3 "$bench/build_pace.py" "$AWSLC_INCLUDE" "$AWSLC_CRYPTO" "$out/before-detail" \
    --detail "$AWSLC_BUILD" --source-root "$PACE_BEFORE"
python3 "$bench/run.py" "$out/after-detail" "$CARGO_TARGET_DIR/release/pace-rustls-handshake-bench" \
    "$out/breakdown.csv" --pace-before "$out/before-detail" --detail --rounds 6 --count 1400
```

在两条 `run.py` 命令末尾加 `--rotate` 并更换输出路径，可交替连接 `localhost` 和 `a.example`。两套 P-256 身份和根都在计时前配置。每个新进程预热 20 次，交替模式在计时开始时继续轮换。

| 列 | 含义 |
|---|---|
| `leaf_us` | 取出已解码的叶证书，或执行完整 DER 解析 |
| `chain_excluding_name_us` | 准备中间证书和上下文、执行链验证及清理，扣除身份参数设置和匹配 |
| `name_us` | 设置 DNS/IP 参数，加上 AWS-LC 验证器内的身份匹配 |
| `issuer_signature_us` | 链验证中调用 `X509_verify` 的时间，已包含在链验证列 |
| `chain_and_name_us` | 上述叶证书、链和主机名三项之和。rustls 计时覆盖完整 WebPKI 验证调用 |
| `certificate_verify_us` | TLS CertificateVerify 对本次握手签名的验证 |
| `client_kx_us` | PACE 完成密钥交换并释放客户端 key share，rustls 完成原生 `ActiveKeyExchange::complete` |
| `ecdh_us`、`decapsulation_us` | PACE 密钥交换中 ECDH 与 ML-KEM 解封装的时间，已包含在密钥交换列 |
| `transcript_us` | 客户端收尾期间，PACE 维护和读取握手记录哈希的时间，rustls 套件哈希提供者处理更新和快照等操作的时间 |

分项构建与主吞吐构建各自独立。表内空值表示该实现的探针未测该子项。
