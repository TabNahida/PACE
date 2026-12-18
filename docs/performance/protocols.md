# HTTP and WebSocket performance investigation

[简体中文](protocols.zh.md) · [Performance](README.md) · [CI architecture coverage](../contributing/ci.md)

Measurements use local Linux unless stated otherwise. HTTP/1 and WebSocket compare PACE with its
own v0.1.1 behavior. The HTTP/2 and HTTP/3 handler-limit experiment uses the
same updated binary for each limit. The older TCP Asio/libuv comparison does not establish
HTTP or WebSocket performance rankings. Remote CI checks functionality and
portability.

The [December CPU path measurements](../../benchmarks/results/cpu-paths-2026-12/README.md) isolate HTTP/1
header field parsing, the Huffman decoder shared by HPACK and QPACK, and TLS and QUIC protection. The same
report compares full and resumed TLS handshakes and bulk throughput with the parent and the historical
libssl probe.

## Native QUIC bulk transport

The December comparison transfers 32 MiB over one stream in 16 KiB writes after a 1 MiB warmup.
The two loopback peers share one reactor. It also times 1,024 round trips with 64-byte requests.
The native sender budgets each queued burst using a common pacing timestamp. On Linux epoll with
UDP offload, median goodput rose from 68.1 to 125.0 MiB/s, compared with 120.4 MiB/s for 0.6.1
with ngtcp2. Per-datagram goodput rose from 64.0 to 100.9 MiB/s. On macOS arm64, native goodput
rose from 131.8 to 237.0 MiB/s, compared with 217.9 MiB/s for 0.6.1.
[Raw trials, latency and Linux profiles](../../benchmarks/results/quic-throughput-2026-12/README.md).

## Repeated downloads on macOS

Enable `--quic=y --protocol_benchmarks=y` in release mode and run `xmake run pace_quic_transport download`
from the repository root. Both loopback peers share a reactor and one native QUIC connection using CUBIC.
One warmup precedes ten 64 MiB downloads with 64 KiB writes. Each JSON line reports throughput through the
receiver's validation and acknowledgment, process CPU time for both peers, packets sent and packets lost.

[Six alternating rounds on macOS arm64](../../benchmarks/results/quic-download-2026-12/trials.jsonl) gave 60
trials per build. Median throughput was 234.8 MiB/s for 1.2.0 (`base`) and 237.4 MiB/s for an experimental
path with fewer coroutine transitions per datagram (`direct`). Median process CPU time was 260.5 and 257.8 ms.
Neither recorded lost packets. The faster build varied by round. These results leave the cause of slower later
downloads open. Version 1.2.1 keeps the original send path. This benchmark excludes downstream proxy and client software.

### Pacing at short RTTs ([#61](https://github.com/TabNahida/PACE/issues/61))

As CUBIC's window grows on lossless loopback, its pacing estimate can exceed one packet per nanosecond.
This estimate is distinct from measured throughput. Each packet cost at least one nanosecond, but idle
credit could round down to zero, shrinking batches over time. The fix uses consistent timing precision
while preserving the byte limit, congestion window checks and UDP submission path.

On macOS 27.2 arm64 (Apple M6, release, OpenSSL), we built the same updated benchmark with the 1.2.1 core
and with only the pacing change. We alternated build order across pairs of runs. Arrows show pooled
medians before and after. Shared CPU time includes both peers. Split CPU time covers only the server,
with a fixed pre-change client.

| Scenario | Pairs | MiB/s | CPU ms/download | Loaded SRTT (µs) |
| --- | ---: | ---: | ---: | ---: |
| Shared, all 10 | 6 | 249.32 → 277.90 | 251.12 → 226.45 | 58.5 → 143 |
| Shared, last 3 | 6 | 215.34 → 278.14 | 292.93 → 226.38 | 34.5 → 145 |
| Split, last 3 | 2 | 194.45 → 300.81 | 237.19 → 167.93 | 26.5 → 90 |
| Split, ACK_FREQUENCY requested, last 3 | 4 | 112.45 → 300.50 | 229.16 → 168.24 | 33.5 → 92 |

For split runs, start `xmake run pace_quic_transport download-server` from the repository root. In a second
terminal run `xmake run pace_quic_transport download-client PORT` with the port printed by the server.
Both peers use a 1 MiB initial stream window and open a new stream per download on one connection.
Shared runs reuse one stream. Append `ack-frequency` to `download` or `download-server` to request fewer ACKs.

All 280 [shared](../../benchmarks/results/quic-pacing-2026-12/trials.jsonl) and
[split](../../benchmarks/results/quic-pacing-2026-12/split.jsonl) downloads recorded zero lost packets.
In shared runs with default ACKs, the first three downloads measured 274.54 → 271.35 MiB/s.
Server packets received in the last three fell from 9,767 to 2,251, including non-ACK traffic.
The later throughput gains came with higher loaded SRTT. In [separate small-message runs](../../benchmarks/results/quic-pacing-2026-12/short.jsonl)
with default ACKs, median per-run p99 round-trip time was 30.38 → 29.10 µs.

### Hysteria 2 loopback downloads

[Six paired rounds](../../benchmarks/results/quic-pacing-2026-12/downstream.jsonl) used tauEDGE 0.1.0-alpha.1
(`fed8cff`, release, C++23) and sing-box 1.14.8 on the same Mac. We linked the same tauEDGE objects against
PACE 1.2.1 twice, changing only the QUIC pacing calculation. Each pair alternated which build ran first.
We restricted tauEDGE's `scripts/bench_download.py` workload to Hysteria 2 with one concurrent download,
one 8 MiB warmup and ten 64 MiB downloads per connection. Timing starts after SOCKS setup.
Each row contains ten ordered throughput samples for one connection.

Across 60 downloads per build, median throughput rose from 194.61 to 302.47 MiB/s. The first three downloads
per connection were similar (290.06 → 291.52 MiB/s). The last three improved in all six pairs, with a pooled
median of 190.75 → 304.58 MiB/s. These results measure application throughput on loopback. They do not isolate
the cost of individual UDP system calls or predict performance on a wide-area network.

## HTTP/3 server throughput

The December follow-up uses one server worker and the same validated 4 KiB response workload for
native PACE, v0.6.1 and nginx. Native PACE extends consecutive QUIC ACK ranges in place, allocates
the stream queue when a second readable fragment needs to wait, and reduces HTTP/3 receive-loop
work. Across nine rotations, the changes raised throughput from 22,372 to 23,133 requests/s.
v0.6.1 served 22,065 and nginx served 60,454. The largest remaining per-request cost in the
native profile is sending UDP datagrams through the kernel.
[Paired trials, profiles and UDP counts](../../benchmarks/results/http3-server-2026-12/README.md).

## HTTP/1 response completion

[Issue #15](https://github.com/TabNahida/PACE/issues/15) identified an avoidable
wait after a fully framed `Connection: close` response. The client had already
parsed the complete message, but `send()` awaited graceful transport shutdown,
including the peer's FIN or TLS close notification, for up to 100 ms.

The default now attempts local shutdown with zero peer-wait budget and returns
the completed response. `client_options` can select an explicit `graceful`
policy and timeout. EOF-delimited responses still need EOF to establish their
message boundary; server-side admission rejection retains its bounded drain.

With an intentionally delayed peer close, ten trials per case gave these
median `send()` times (connect and TLS handshake excluded):

| Transport | Peer close delay | v0.1.1 | Updated default |
|---|---:|---:|---:|
| TCP | 50 ms | 50.1444 ms | 0.0187 ms |
| TLS | 50 ms | 50.2601 ms | 0.1098 ms |

For every updated closing-response sample with a 1, 10, 50 or 200 ms peer delay,
the client finished before the peer began closing. EOF-delimited responses
continued to wait for EOF, and the explicit graceful policy retained the wait.
This isolates teardown latency in a two-byte response; it is not an HTTP
throughput multiplier. Both endpoints set TCP_NODELAY. An initial diagnostic
without that setting is retained separately because delayed ACK/Nagle behavior
confounded its TLS timings.

[Complete HTTP data, configuration and build provenance](../../benchmarks/results/http-close-linux-2026-10-23/README.md).

## WebSocket frame processing

The previous decoder read the prefix, optional length, mask and payload into
separate exact-size buffers. Short frames therefore required several receive
calls even when their bytes were already available. Each data frame also
allocated a temporary payload and copied it into the final message; outgoing
frames allocated fresh storage.

The updated implementation uses an 8 KiB read-ahead buffer, copies data fragments
directly into the final message, and reuses outgoing frame capacity. Larger
payloads can bypass the read-ahead buffer. Masking processes eight bytes at a
time using alignment-safe copies and a repeated key, with a byte-wise tail;
the implementation works in either byte order. Frame validation, masking randomness,
UTF-8 checks and limits retain their existing semantics. The tradeoff is an
additional 8 KiB per stream and retained send-buffer capacity; this is not a
claim of lower connection memory usage.

Median roundtrips per second from ten alternating trials per workload:

| Payload / fragmentation | v0.1.1 | Updated | Change |
|---|---:|---:|---:|
| 64 B / single frame | 256,431 | 330,083 | +28.7% |
| 16 KiB / single frame | 44,342 | 158,337 | +257.1% |
| 64 KiB / 1 KiB fragments | 3,339 | 6,252 | +87.2% |

[WebSocket measurements and reproducible commands](../../benchmarks/results/websocket-linux-2026-10-23/README.md)
include ten alternating trials per fixed workload and separate syscall-count
diagnostics. Both peers share a single reactor and thread. Every binary message
has an incrementing sequence and its entire echoed payload is verified. TLS,
multi-worker scaling and other WebSocket libraries are outside this experiment.
The public stream still permits one asynchronous operation at a time.

## HTTP/2 and HTTP/3 handler concurrency

The bottleneck was in PACE's adapter: its protocol loop awaited each application
handler before processing the next completed request. A slow asynchronous
handler consequently delayed unrelated streams on the same connection.

The adapter now dispatches handlers up to `max_concurrent_handlers`, additionally
bounded by the stream limit. One driver owns the nghttp session and transport;
handlers place completed responses in a bounded queue and wake that driver.
This allows network progress and independent streams to continue while a handler
awaits I/O. It does not make CPU-bound handlers parallel on one reactor. Worker
placement remains the mechanism for parallel CPU execution.

In a controlled local Linux probe, each batch contains 16 requests whose handlers
each await a 10 ms timer. Ten batches per configuration, using the same updated
binary and excluding connect/handshake, produced these medians:

| Protocol | Handler limit 1 | Handler limit 8 |
|---|---:|---:|
| HTTP/2 over TCP | 163.036 ms | 20.500 ms |
| HTTP/2 over TLS | 163.167 ms | 20.847 ms |
| HTTP/3 | 164.040 ms | 21.016 ms |

All responses and observed handler peaks were validated. The approximately
eightfold improvement is the expected overlap of this synthetic asynchronous
work, not a general throughput result or a direct old/new binary comparison.
[Raw batches, environment and reproduction](../../benchmarks/results/protocol-multiplex-linux-2026-10-23/README.md).

HTTP/2 uses nonblocking TCP/TLS progress with explicit readiness wakeups and
preserves TLS retry buffers. It also batches generated frames at a 64 KiB
threshold, potentially including one final frame. The TLS path reserves 128 KiB
of bounded ciphertext buffers per connection so simultaneous writes can keep
receiving under socket backpressure. HTTP/3 wakes its existing
QUIC event driver. Neither HTTP adapter adds a periodic polling timer. The
historical benchmark above used Linux timerfd; the current QUIC transport uses
PACE's cancellable callback timers on POSIX. The measurements above predate that integration and the
removal of the legacy engines. Setting the handler
limit to one retains sequential application dispatch.

See the [HTTP/2](../reference/http2/README.md) and [HTTP/3](../reference/http3/README.md) references
for bounds, handler lifetime and cancellation contracts. Regression tests cover
overlapping handlers, stream limits, out-of-order completion, large responses,
TLS backpressure and completion after a disconnected peer.
