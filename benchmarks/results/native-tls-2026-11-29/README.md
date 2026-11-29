# TLS loopback, 2026-11-29

Median of five runs on the same macOS arm64 host with the release build and OpenSSL 3.5.7. Each run opened 200 sequential verified TCP/TLS connections and received a one-byte acknowledgement per connection. Both directions used the same counting transport. The wire column counts handshake writes before the local handshake returned at each endpoint. Bulk throughput measures 32 MiB over a separate connection using 16 KiB writes and a final acknowledgement. The order of the historical and native executables alternated between runs.

| Mode | Connections/s | Mean handshake bytes | Bulk MiB/s |
|---|---:|---:|---:|
| v0.6.1 defaults | 935 | 3,476 | 1,654 |
| Native TLS 1.3, X25519 | 1,190 | 1,290 | 1,597 |
| Native TLS 1.3, X25519MLKEM768 | 867 | 4,814 | 1,613 |

The native hybrid configuration added about 3,524 wire bytes per connection in this setup. Its default GREASE ECH payload also grows with the size of ClientHello. Certificate compression and session resumption were disabled. The v0.6.1 executable used its own default group policy. These are end-to-end measurements including socket setup, the runtime and cryptography. [Individual runs](loopback.csv)

Build the native probe with `--native_tls=y --crypto=openssl --protocol_benchmarks=y --certificate_compression=none`, then run `xmake run pace_tls_bench tests/certs`. The historical executable used the same [probe source](../../tls_handshake.cpp) compiled against the headers and release libraries from tag `v0.6.1`, with `PACE_HAS_TLS` defined.
