# Linux socket I/O, December 2026

The performance host was the Debian 13 KVM guest with a Linux 7.3 kernel, 16 Xeon E5-2683 v4 vCPUs and
31 GiB of RAM. The comparison uses release builds with GCC 14. PACE kept epoll as the automatic Linux backend.

The parent is `ddb6d58fa5069424f6ea56ec0acdabbd281d2f00`. The release anchor is
`v0.6.1` (`3ea97405948ed3e52a9c7a80cb3dc2eb6c3f027d`). The release ring build can run epoll and
readiness io_uring. The historical gateway data also carries separate results for both backends.
[Archived 0.6.1 Linux baseline](../baseline-0.6.1-linux-x86_64/README.md).

## Socket and QUIC probes

Values are medians and full min–max ranges from five trials. All 55 probe rounds started below 0.62
one-minute load. [Probe summaries and raw-trial directory](probes/summary.md).

| Variant | UDP single, MiB/s | UDP mmsg, MiB/s | UDP GSO/GRO, MiB/s | TCP relay copy, MiB/s | TCP relay splice, MiB/s |
|:--|--:|--:|--:|--:|--:|
| Parent epoll | 280.0 (269.0–282.3) | 417.2 (396.1–423.7) | 1,536.8 (1,407.7–1,615.8) | 770.1 (742.2–786.1) | 1,008.9 (995.2–1,009.4) |
| Parent readiness io_uring | 280.0 (275.5–281.2) | 416.1 (411.6–422.6) | 1,547.5 (1,525.1–1,568.8) | 751.9 (735.3–783.9) | 998.8 (968.4–1,006.6) |
| Candidate epoll | 268.9 (261.3–276.0) | 420.1 (410.1–422.4) | 1,500.1 (1,395.4–1,572.9) | 755.2 (723.8–824.6) | 1,012.8 (973.8–1,023.1) |
| Candidate completion io_uring | 173.3 (170.9–176.8) | 415.1 (407.6–422.2) | 965.0 (905.9–975.0) | 547.7 (496.4–562.1) | 1,010.0 (994.6–1,045.5) |

On candidate epoll, UDP mmsg moved 1.56 times as much data as single datagrams, and GSO/GRO moved
5.58 times as much. The public UDP probe measures the socket primitives, which the parent already
exposed. The native QUIC measurements below evaluate the new integration. The candidate's pipe-based
relay gained 34% over its copy loop. Both experimental zero-copy settings lowered copy-relay throughput
on the completion backend. `IORING_OP_SEND_ZC` measured 531.6 (513.0–534.0) MiB/s and `MSG_ZEROCOPY`
measured 511.9 (504.1–531.7) MiB/s, compared with 547.7 (496.4–562.1) MiB/s using copied sends.
The relay and UDP throughput workloads use loopback.

| Variant | QUIC bulk goodput, MiB/s | QUIC 64 B median RTT, µs |
|:--|--:|--:|
| 0.6.1 epoll | 121.5 (118.9–125.9) | 53.3 (48.0–56.6) |
| 0.6.1 readiness io_uring | 125.6 (120.2–129.4) | 57.0 (54.1–59.0) |
| Parent epoll | 65.0 (61.0–67.9) | 48.2 (48.0–52.8) |
| Parent readiness io_uring | 63.2 (61.0–64.1) | 50.5 (47.4–52.4) |
| Candidate epoll, single datagrams | 62.6 (57.6–63.4) | 51.3 (47.3–52.1) |
| Candidate epoll, mmsg | 62.4 (57.2–67.7) | 54.0 (52.7–57.0) |
| Candidate epoll, mmsg and GSO/GRO | 66.8 (63.8–69.2) | 52.7 (49.8–58.6) |
| Candidate completion io_uring, mmsg and GSO/GRO | 57.9 (46.2–61.7) | 59.6 (55.4–63.0) |
| Candidate multishot receive io_uring, mmsg and GSO/GRO | 55.9 (44.8–56.8) | 62.4 (57.8–65.7) |

The offload setting improved candidate epoll QUIC bulk goodput by 6.6% over single datagrams. The
ranges overlap. PACE 0.6.1 used a different QUIC implementation. The completed UDP exchange
probe measured 66.8 µs on candidate epoll and 74.8 µs on completion io_uring, compared with
65.1 µs on parent epoll, 60.9 µs on parent readiness io_uring and 60.5/58.1 µs on 0.6.1. These
figures support keeping epoll as the Linux default and leaving multishot receive and zero-copy sends opt-in.

## I/O review follow-up

The review measurements used the same Linux host and GCC 14 release build. Seven paired trials alternated
single-shot and multishot accept. The timed interval covers accepting and closing 32 bursts of 128 queued
loopback connections each. Five paired trials alternated copying and splice through an actual SOCKS5
CONNECT relay, validating 256 MiB and the relay's byte counts per trial. Five trials also rotated the
native QUIC UDP modes and compared copied sends with request-scoped zero-copy sends. All trials validated.
The one-minute load average was 5.42 before the locked run. [Raw trials](review-trials.jsonl).

| Workload | Variant | Median (min–max) |
|:--|:--|--:|
| Queued TCP accepts, connections/s | io_uring single-shot | 85,943 (81,254–88,866) |
| Queued TCP accepts, connections/s | io_uring multishot | 117,725 (110,433–123,584) |
| SOCKS5 relay, MiB/s | epoll copy | 795.3 (722.4–813.3) |
| SOCKS5 relay, MiB/s | epoll splice | 967.6 (961.2–993.2) |
| Native QUIC bulk, MiB/s | epoll single datagrams | 61.2 (58.1–64.8) |
| Native QUIC bulk, MiB/s | epoll mmsg | 61.2 (60.0–64.8) |
| Native QUIC bulk, MiB/s | epoll mmsg and GSO/GRO | 63.5 (62.8–65.6) |
| Native QUIC 64 B median RTT, µs | epoll single datagrams | 49.8 (46.5–51.1) |
| Native QUIC 64 B median RTT, µs | epoll mmsg | 55.7 (53.1–57.9) |
| Native QUIC 64 B median RTT, µs | epoll mmsg and GSO/GRO | 53.8 (53.2–55.4) |
| Direct TCP copy relay, MiB/s | io_uring ordinary sends | 482.0 (465.9–501.5) |
| Direct TCP copy relay, MiB/s | io_uring `IORING_OP_SEND_ZC` | 469.9 (436.6–485.1) |

Multishot accepted 37% more queued connections per second on this workload and remains enabled where
supported. Splice increased SOCKS5 relay throughput by 22%. With the dequeue-time MTU check, GSO/GRO
delivered 4% more bulk goodput than single datagrams. Request-scoped zero-copy stays opt-in. The historical
`MSG_ZEROCOPY` row describes the earlier implementation. The `msg` setting now uses ordinary sends.

Build with `--uring=y --proxy=y --quic=y --scaling=y --protocol_benchmarks=y`. Run these commands from the
source directory, reversing the order of the variants on alternating trials.

```sh
PACE_IO_BACKEND=io_uring PACE_URING_ACCEPT=single ./pace_socket_throughput accept-burst 32
PACE_IO_BACKEND=io_uring ./pace_socket_throughput accept-burst 32
PACE_IO_BACKEND=epoll ./pace_socket_throughput socks-copy 1024
PACE_IO_BACKEND=epoll ./pace_socket_throughput socks-splice 1024
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=offload ./pace_quic_transport bulk
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=offload ./pace_quic_transport latency
PACE_IO_BACKEND=io_uring PACE_TCP_ZEROCOPY=off ./pace_socket_throughput relay-copy 1024
PACE_IO_BACKEND=io_uring PACE_TCP_ZEROCOPY=uring ./pace_socket_throughput relay-copy 1024
```

Run the QUIC commands with `PACE_QUIC_UDP=single` and `PACE_QUIC_UDP=mmsg` for the other variants. Substitute
the paths to the built binaries.

## Protocol sweep

TCP echo, HTTP close, WebSocket, HTTP multiplexing and scaling each produced five validated trials
per variant. All 20 outer trials began below 1.44 one-minute load. The table shows the median and
min–max for representative workloads. For a workload with several measurements per outer trial,
the candidate and parent columns summarize the five trial medians. The release column uses the
archived 0.6.1 data. [Protocol summaries and raw-trial directory](protocols/summary.md).

| Workload | 0.6.1 epoll | Parent epoll | Parent readiness io_uring | Candidate epoll | Candidate completion io_uring |
|:--|--:|--:|--:|--:|--:|
| TCP echo, thousand requests/s | 102.8 (83.7–105.2) | 101.9 (84.6–106.7) | 97.0 (84.4–98.9) | 103.9 (101.8–104.5) | 113.0 (87.3–114.1) |
| WebSocket 64 B, thousand roundtrips/s | 78.1 (76.5–83.3) | 77.0 (73.8–81.9) | 62.2 (56.2–64.8) | 77.8 (72.4–80.0) | 67.1 (64.4–68.1) |
| HTTP close TCP, request ms | 0.052 (0.033–0.123) | 0.051 (0.050–0.052) | 0.055 (0.054–0.058) | 0.051 (0.051–0.052) | 0.056 (0.055–0.057) |
| HTTP/2 multiplex, 8 handlers, batch ms | 20.87 (20.66–21.25) | 20.87 (20.86–20.89) | 20.78 (20.75–20.86) | 20.92 (20.85–20.94) | 20.77 (20.71–20.83) |
| Runtime scaling, 4 workers, thousand requests/s | 173.0 (167.1–181.0) | 170.7 (164.8–182.5) | 178.5 (159.3–188.2) | 167.0 (165.3–180.9) | 160.5 (150.1–182.1) |

Completion io_uring improved median TCP echo throughput by 17% over the parent's readiness io_uring.
The candidate epoll backend delivered higher WebSocket, UDP and QUIC medians than candidate
completion io_uring. Epoll remains the default.

The gateway proxy case in the original sweep recorded warmup failures. The parent and candidate
PACE origin processes reported `cannot await an empty task`. The gateway runner saved each
validated record and the error from each unsuccessful backend in the same trial directory.

Using the same 0.6.1 origin binary for every gateway variant recovered all 20 nginx trials.
Nginx reached 30,178 requests/s (26,037–32,115) over loopback. The archived 0.6.1 result for the
same nginx workload was 29,200 (27,797–31,946). The parent and candidate PACE gateways still
failed warmup with the fixed origin, so their proxy throughput is unavailable. The supplemental
manifest records the origin binary hash. Reproduce this sweep with `--suites http_gateway` and
`--gateway-origin` pointing to the 0.6.1 `pace_http_gateway` binary.
[Fixed-origin gateway summaries and raw trials](gateway-fixed-origin/summary.md).

## Workloads and reproduction

Configure the parent and candidate with the same release build options:

```sh
xmake f -P . -c -m release -o build/release --uring=y --tls=y --dns=y --http2=y --http3=y --quic=y \
  --proxy=y --benchmarks=y --components=y --scaling=y --protocol_benchmarks=y --tests=y --examples=n -y
xmake -P .
```

For the parent, build the new socket throughput probe against the original `pace_net` and `pace_runtime`
libraries. The parent throughput executable linked the host liburing 2.9. The xmake builds used
the packaged liburing 2.12. The probe only uses public APIs available on the parent. Its UDP workload exchanges eight
1200-byte datagrams per iteration. Its TCP relay workload sends and validates 256 MiB through an extra
loopback hop. The 0.6.1 archive predates the probe and supplies the comparable protocol and UDP exchange
anchors.

Run `scripts/run_linux_io.py` under the host's exclusive benchmark lock. The runner rotates the
variant order each trial and starts a variant when the one-minute load is at most 3.0 and a two-second
CPU sample is at least 90% idle. Each trial directory records the
load snapshots, binary hashes, build settings and the raw output of the selected suites. The gateway
comparison uses the one-worker uncached proxy case from the historical suite, with nginx trials using the same workload. The manifest gives the positional values for each `--variant` and the
suites to pass to `--suites`. Repeat each variant five times.

The socket and QUIC probes used the candidate before the TLS read cancellation fix. They use raw
TCP, UDP and QUIC's independent TLS handshake. The protocol sweep uses the candidate with the
interruptible TLS reads and the HTTP/2 pool shutdown fix.

## Correctness runs

The all-protocol macOS arm64 build passed all 23 test targets. Both MinGW architectures compiled
the all-protocol build. Windows runtime correctness and performance are pending a Windows runner.

On the Linux host, `xmake test -P . -v -j 1` passed 17 of 24 targets with epoll and with io_uring.
The same seven targets failed in the parent build on both backends: direct client, HTTP extended,
HTTP services, TLS native, network, proxy and unified client. The failures included
`cannot await an empty task` and HTTP 400 responses. The HTTP/2 suite passed on both candidate backends
after the pooled TLS shutdown fix.

The Linux provided-buffer, UDP and native QUIC runs passed all three selected targets, including the
80 QUIC cases. The ASan/UBSan build passed four selected targets with `IORING_OP_SEND_ZC`, then two
with `MSG_ZEROCOPY`. Both runs exercised cancellation of a backpressured write. Blocking
`io_uring_setup` with seccomp exercised complete fallback to epoll.
