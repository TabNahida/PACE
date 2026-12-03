# TCP TLS on macOS arm64, 2026-12-02

[简体中文](README.zh.md) · [Raw runs](runs.csv)

Both programs ran on macOS 27.2.1 with Apple Clang 21.0.0 and the same OpenSSL 3.5.7 crypto build
(`-O3`). The baseline is PACE at `86b4a7a`, using its libssl-backed TCP stream. The
[baseline patch](libssl-benchmark.patch) exposes the session ticket, group and cipher controls needed by the probe.
The new program uses the PACE TLS stream with certificate compression off.

Each program ran three times. The execution order was libssl/PACE, PACE/libssl, libssl/PACE. Each handshake
case warms up with one connection and measures 200 sequential, verified loopback connections with TCP_NODELAY.
Timing includes socket setup, the TLS handshake and a one-byte acknowledgement. The probe exchanges
`close_notify` outside the timed interval to retain resumable tickets. Both peers assert the expected resumption
state on every connection. The full cases disable tickets. The resumed cases use one ticket per connection.

Bulk timing starts after a separate full handshake and measures 32 MiB in 16 KiB application writes and a
one-byte acknowledgement. The handshake rows use AES-128-GCM. The bulk rows use P-256 and X25519.

| Mode | Certificate | Group or bulk cipher | libssl | PACE TLS | Change |
|:--|:--|:--|--:|--:|--:|
| Full handshakes/s | ECDSA P-256 | X25519 | 4,116 | 3,934 | −4.4% |
| Resumed handshakes/s | ECDSA P-256 | X25519 | 5,818 | 4,403 | −24.3% |
| Full handshakes/s | ECDSA P-256 | X25519MLKEM768 | 3,524 | 3,358 | −4.7% |
| Resumed handshakes/s | ECDSA P-256 | X25519MLKEM768 | 4,593 | 3,656 | −20.4% |
| Full handshakes/s | RSA 2048 | X25519 | 2,095 | 2,058 | −1.7% |
| Resumed handshakes/s | RSA 2048 | X25519 | 5,867 | 4,461 | −24.0% |
| Full handshakes/s | RSA 2048 | X25519MLKEM768 | 1,903 | 1,871 | −1.7% |
| Resumed handshakes/s | RSA 2048 | X25519MLKEM768 | 4,631 | 3,680 | −20.5% |
| Bulk MiB/s | ECDSA P-256 | AES-128-GCM | 2,133 | 2,238 | +4.9% |
| Bulk MiB/s | ECDSA P-256 | ChaCha20-Poly1305 | 936 | 953 | +1.8% |

The table uses the median of the three rates. Resumed PACE handshakes took about 54–56 µs more per connection.
PACE revalidates the ticket's certificate chain, current trust policy, peer name and validity interval before
offering a PSK. The libssl probe reuses the authenticated `SSL_SESSION`. The prior same-provider X.509 probe measured
about 40 µs for a P-256 chain and host verification, which accounts for much of the observed gap.
PACE retains those checks when using a ticket. The resumed case also covers ticket protection, scope checks and
PSK binder work. The loopback probe measures the combined cost.
[Provider timings](../tls-handshake-2026-11-29/README.md) · [PSK validation](../../../src/tls/handshake.cpp)

The record path processes complete ciphertext records directly from the input span, moves the first authenticated
plaintext buffer to the caller's pending data, and creates an output gate only when writing is contended. Bulk
throughput is within 5% of libssl for both ciphers, with higher medians in these runs.

## Review rerun, 2026-12-03

The review build uses a cached certificate verification result bound to the ticket and the current
verification policy. It also reuses the PSK early secret for the binder and handshake key schedule.
Both programs ran three more times under the same conditions and in the same order as above.
[Raw review runs](review-runs.csv)

| Resumed handshakes/s | Group | libssl | PACE TLS | Change |
|:--|:--|--:|--:|--:|
| ECDSA P-256 | X25519 | 5,812 | 5,525 | −4.9% |
| ECDSA P-256 | X25519MLKEM768 | 4,633 | 4,374 | −5.6% |
| RSA 2048 | X25519 | 5,836 | 5,520 | −5.4% |
| RSA 2048 | X25519MLKEM768 | 4,632 | 4,346 | −6.2% |

Full handshake medians ranged from 0.6% slower to 4.0% faster. Bulk throughput rose 4.0% for
AES-128-GCM and 3.1% for ChaCha20-Poly1305. The remaining resumption difference is about 9–14 µs
per connection. The cache skips DER parsing and X.509 path validation on a hit. Each renewed ticket
still copies the authenticated chain and verification inputs for the next connection. With libssl,
the benchmark retains the authenticated `SSL_SESSION` directly. The loopback measurement also
includes both engines' PSK processing, key agreement and record setup, so it does not isolate the
cost of those differences.

## Reproduce

Build the current probe, then archive the baseline into a separate build directory and apply the benchmark patch.
Set `provider` to the xmake installation directory for the OpenSSL 3.5.7 package with `-O3`.

```sh
xmake f -P . -m release -o build/tls-bench --tls=y --protocol_benchmarks=y --certificate_compression=none -y
xmake -P . pace_tls_bench
mkdir -p build/tls-bench-base
git archive 86b4a7a | tar -xf - -C build/tls-bench-base
(
  cd build/tls-bench-base
  patch -p1 < ../../benchmarks/results/tcp-tls-2026-12-02/libssl-benchmark.patch
  xmake f -P . -m release -o build/release --tls=y --http1=n --websocket=n --tests=n -y
  xmake -P . pace_tls
)
base=build/tls-bench-base
clang++ -O3 -DNDEBUG -std=c++20 -DPACE_HAS_TLS -DPACE_HAS_CRYPTO -DPACE_BENCH_LIBSSL \
  -I"$base/include" -I"$base/src" -I"$provider/include" benchmarks/tls_handshake.cpp \
  -L"$base/build/release/macosx/arm64/release" -lpace_tls -lpace_crypto -lpace_net -lpace_runtime \
  "$provider/lib/libssl.a" "$provider/lib/libcrypto.a" -framework Security -framework CoreFoundation \
  -pthread -o build/tls-bench-libssl
```

Use a loopback fixture directory with an ECDSA P-256 root `ca.pem` and two matching certificate and key
pairs. Name the P-256 pair `localhost.pem` / `localhost-key.pem` and the RSA 2048 pair `rsa.pem` /
`rsa-key.pem`. Give both leaf certificates the DNS SAN `localhost` and the serverAuth EKU. Pass that directory
to each executable. [Probe](../../tls_handshake.cpp)
