# CPU cost and idle memory on macOS arm64

Use **balanced** for a mix of small messages and frequent task bursts. Choose **low-memory** when many
UDP receives wait together or HTTP/2 and WebSocket connections stay open after a large message.
Choose **low-cpu** for CPU-constrained services that handle concurrent DNS queries or small UDP packets.
The TLS echo probe saw little difference between balanced and low-memory in this test.

## Memory after a burst

The [eight-round comparison](profiles.json) measures both ends of each connection in a single process.
These are median process RSS values in MiB. The UDP retained-packet row uses peak RSS. The other rows
sample current RSS with the sockets still open. The final column is the earlier implementation for comparison.

| Workload | throughput | balanced | low-memory | low-cpu | previous low-memory |
|---|---:|---:|---:|---:|---:|
| 128 pending UDP receives | 10.20 | 10.20 | 2.25 | 2.25 | 10.22 |
| 1,024 retained 64-byte UDP packets | 66.12 | 2.02 | 2.00 | 2.00 | 2.02 |
| 96 HTTP/2 pairs after 130 KiB + 7 bytes each way | 71.75 | 55.73 | 15.61 | 71.98 | 55.96 |
| 96 WebSocket pairs after 60,000 bytes each way | 32.12 | 31.35 | 6.95 | 32.12 | 30.95 |
| 64 TLS pairs after copied reads | 13.87 | 11.82 | 11.81 | 13.84 | 11.84 |

The clearest differences from balanced came from releasing large buffers while a connection is idle.
The HTTP/2 driver waits for the last stream and output to drain. Low-memory WebSocket clients retained
192 KiB of read-ahead in total and zero bytes of masked output storage immediately after the large sends.
The UDP wait test used kqueue. Submitted IOCP and io_uring operations must keep their own receive storage
until completion. A worker may still retain a spare 64 KiB window.

## CPU per completed operation

Each value is the median process user plus system CPU time in nanoseconds divided by completed work.
The first five rows use the [24-round repeat](repeat.json) of the shortest phases. Remaining rows come
from the eight-round run. CPU includes the loopback peer, validation and protocol work.

| Operation | throughput | balanced | low-memory | low-cpu |
|---|---:|---:|---:|---:|
| Child task in a 1,024-task burst | 10.06 | 10.72 | 18.14 | 9.38 |
| DNS TCP query in a batch of 64 | 2,209 | 2,064 | 2,225 | 1,118 |
| UDP packet consumed immediately | 4,958 | 4,968 | 4,487 | 4,439 |
| UDP packet retained by the caller | 8,741 | 5,000 | 4,437 | 4,442 |
| HTTP/1 request on a warm connection | 7,977 | 7,987 | 7,837 | 7,862 |
| HTTP/2 small echo | 20,689 | 20,699 | 20,924 | 20,976 |
| WebSocket small echo | 7,017 | 6,980 | 6,939 | 7,024 |
| TLS echo | 8,700 | 8,639 | 8,641 | 8,636 |
| Cross-worker callback | 441 | 438 | 419 | 350 |

Reducing the frame cache from 128 KiB to 32 KiB cost about **69% more CPU per child** than balanced in
the repeat. Instructions per child went from 232 to 503. The first run also showed this allocation cost,
with 61.12 ns versus 33.07 ns. Timings varied widely even among the three modes with identical frame
cache budgets. Avoid ranking those three on this test.

Low-cpu used **46% less CPU per DNS query** than balanced in the repeat. Instructions per query fell from
26,453 to 14,888. In the eight-round comparison the same profile went from 1,281 to 774 ns per query
across revisions. The separate counter probe saw eight sends and one or two receive attempts for 64 queued
queries in the new mode. The former low-power mode used eight sends and about 130 receives. The peer sent
all answers together. Replies spread out over time will need more reads.

For UDP, keeping all results alive makes the throughput profile allocate a full receive window per packet.
Immediate consumption gave a smaller advantage of about 11% for low-cpu versus balanced. In HTTP/1,
low-cpu had zero extra blocking polls in eight idle periods versus eight for balanced. CPU time per request
stayed close to the other modes.

## Throughput and latency

These medians come from the eight-round run. The small-echo p99 is the median of process p99s. Bulk CPU
and throughput count payload bytes in both directions. Initial large transfers can favor a smaller buffer
because they avoid growing a second allocation on every connection.

| Metric | throughput | balanced | low-memory | low-cpu |
|---|---:|---:|---:|---:|
| HTTP/2 small echoes/s | 41,254 | 41,684 | 40,444 | 40,801 |
| HTTP/2 small p99, µs | 564 | 530 | 534 | 541 |
| HTTP/2 bulk MiB/s | 1,352 | 1,332 | 1,516 | 1,367 |
| HTTP/2 bulk CPU ms/MiB | 0.531 | 0.485 | 0.393 | 0.519 |
| WebSocket small echoes/s | 91,545 | 93,065 | 92,802 | 91,480 |
| WebSocket small p99, µs | 22.35 | 19.69 | 22.40 | 22.42 |
| WebSocket bulk MiB/s | 2,783 | 2,638 | 4,068 | 2,491 |
| WebSocket bulk CPU ms/MiB | 0.305 | 0.315 | 0.196 | 0.324 |

The bulk phase sends one large echo per connection. A sustained series of large messages on one connection
can favor keeping the buffers. These measurements do not establish service-only RSS, behavior under a CPU
quota, or performance on other kernels. Measure the target application at equal offered load and check
completed requests and errors alongside CPU, RSS and p99.

## Reproduction

The comparison used Apple M6, macOS 27.2.1 arm64, Apple Clang 21.0.0, C++20 release, OpenSSL and kqueue.
Follow the [build instructions](../../components.md#network-and-cross-worker-measurements) at `6fca4cce`.
Only `dns` and `http_idle` used stage profiling. Every sample launched a fresh process. The runner
rotated profile order and alternated which build went first.

For the paired run add `--baseline-dir /path/to/before/probes`. The baseline used `95f0a7fb` with the same
probe sources and benchmark targets. Its internal WebSocket observer gained the same input-capacity getter.
The old enum member and display string were spelled `low_cpu` and `low-cpu` in the temporary baseline to
pair the old low-power implementation with the new low-cpu mode. Its build option remained `low-power`.
The second run used the new build only with `--probes dns_cpu http1 udp frames --rounds 24`.
Both files retain raw observations, executable hashes and medians. Paths are shortened to filenames.
