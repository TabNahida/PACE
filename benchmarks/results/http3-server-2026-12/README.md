# HTTP/3 server throughput, December 2026

[简体中文](README.zh.md) · [Performance report](../../../docs/performance/comparisons.md)

## Workload and builds

The December external comparison measured 21.3 thousand requests/s for native PACE, 60.2 thousand
for nginx and 66.0 thousand for H2O. This follow-up repeats the 4 KiB case on the same Debian 13
x86-64 NAS with an Intel Xeon E5-2683 v4, IPv4 loopback and mutually exclusive CPU sets.
The server runs one worker on CPU 4. Four client threads run on CPUs 8–15 with eight
connections and eight request loops per connection. Curl verifies the protocol and complete
response three times before each trial. The common PACE load generator verifies the status,
length and every byte of each response. The timed window is two seconds, including client and
connection startup. Peers rotate on every trial. Each summary reports the median and observed
range. [Original workload](../external-2026-12/README.md)

| Implementation | Build |
|:--|:--|
| PACE parent and load generator | `a9e62f36ec62c3f83cb678b495a30036c281e1f4`, GCC 14, xmake `releasedbg`, epoll, OpenSSL 3.5.7 crypto |
| PACE v0.6.1 | Tag `3ea97405948ed3e52a9c7a80cb3dc2eb6c3f027d`, same compiler, build mode and I/O backend, nghttp3 1.18.0, ngtcp2 1.26.0 and OpenSSL 3.5.7 |
| nginx | System nginx 1.26.3 (Debian `1.26.3-3+deb13u12`), OpenSSL 3.5.9 at runtime |

Both PACE servers construct a buffered 4 KiB response in the same handler. nginx serves a warmed
static file with the original configuration, including `quic_gso on`. The load generator offers
TLS 1.3 with X25519 and AES-128-GCM. All peers use the same P-256 certificate fixture.
The executable hashes, CPU sets, commands and tool versions are in each trial directory.

## Release comparison

| Server | Requests/s, median [range] | p50 (µs) | p99 (µs) | Server CPU (µs/request) |
|:--|--:|--:|--:|--:|
| PACE parent | 22,531 [22,325–22,984] | 2,791 | 3,427 | 44.21 |
| PACE v0.6.1 | 22,413 [21,483–23,730] | 2,858 | 3,388 | 44.39 |
| nginx | 59,352 [56,784–62,623] | 1,054 | 1,470 | 16.68 |

Nine rotated trials put the release at 1.004 times the parent on the median paired
trial. The parent had no measurable regression against v0.6.1. Median cycles per
request from three separate `perf stat` runs were 106.5k for the parent, 110.7k for
v0.6.1 and 40.6k for nginx. nginx completed 2.61 times as many requests per second as
the parent on the median paired throughput trial.
[Raw trials](raw/baseline/trials.jsonl) · [Perf stat](raw/stat-per-request.csv)

## Where the time goes

`perf record -g` samples cycles at 997 Hz for four seconds of load for each server.
The profile attaches to the nginx worker and to the main thread for each PACE server.
The table apportions measured server CPU per request using the sampled cycle shares.
Attribution follows the closest recognizable stack frame. Allocation stays in its own
row even if called from the packet writer or a parser. Some kernel stacks lack the
originating syscall, and stripped nginx and library symbols limit attribution.
The CSV includes per-stage sample counts, cycle shares and unattributed work.

| Stage (estimated µs/request) | PACE parent | v0.6.1 | nginx |
|:--|--:|--:|--:|
| UDP receive, kernel and userspace | 1.20 | 0.37 | 0.72 |
| UDP send, kernel and userspace | 15.72 | 15.43 | 2.96 |
| QUIC packet protection, receive / send | 0.45 / 3.82 | 0.36 / 4.14 | 0.37 / 2.28 |
| QUIC receive and frame processing | 0.49 | 1.00 | 0.01 |
| ACK generation and range tracking | 0.09 | 0.18 | 0.02 |
| Received ACK and loss recovery | 0.98 | 1.34 | 0.28 |
| Stream and flow control | 3.87 | 2.63 | 0.95 |
| QUIC packet writer | 5.58 | 4.53 | 1.41 |
| HTTP/3 framing | 6.05 | 4.07 | 0.75 |
| QPACK | 1.24 | 1.05 | 1.08 |
| Request routing and handler | 1.85 | 0.81 | 3.39 |
| Allocation | 2.10 | 1.31 | 0.47 |
| Coroutine and event scheduling | 1.33 | 1.29 | 1.32 |

PACE spends 52.5% of its sampled cycles on UDP send, the QUIC packet writer and send-side
packet protection. Kernel UDP send accounts for 31.1% by itself. The extra HTTP/3 and stream
bookkeeping relative to v0.6.1 sits alongside similar overall CPU cost. QPACK accounts for
about 2.6% of PACE cycles and 1.24 µs per request, compared with 1.08 µs for nginx.
[Stage CSV](raw/stage-cpu.csv) · [Call stacks and self profiles](raw/profiles/)

The NAS denies access to syscall tracepoints. Separate runs interpose libc's epoll and UDP
calls, including calls that return `EAGAIN`. Successful sends and receives are counted
as UDP datagrams after interpreting `UDP_SEGMENT` and `UDP_GRO` ancillary data.
At steady state, a short-header QUIC packet occupies the remainder of its UDP
datagram. The short startup can also coalesce long-header packets in a datagram.
The interposer is enabled only for the server in these runs.
[UDP call counts](raw/udp-per-request.csv)

| Server | Receive calls/request | Received datagrams/request | Send calls/request | Sent datagrams/request | Sent datagrams via GSO | Largest sent UDP payload |
|:--|--:|--:|--:|--:|--:|--:|
| PACE parent | 0.276 | 0.777 | 0.635 | 4.135 | 13.5% | 1,472 B |
| v0.6.1 | 0.647 | 0.616 | 4.248 | 4.248 | 0% | 1,200 B |
| nginx | 0.252 | 0.252 | 0.252 | 0.399 | 40.0% | 65,500 B |
| nginx, 1,472-byte ceiling | 0.252 | 0.252 | 0.250 | 3.145 | 96.0% | 1,472 B |

The parent mostly sends with `sendmmsg` and receives with `recvmmsg`. v0.6.1 uses
`sendto` and `recvfrom`, while nginx uses `sendmsg` and `recvmsg` here.
No peer received a GRO-coalesced message in the instrumented windows.

A second client advertises a 1,472-byte maximum UDP payload, the native server's maximum
on this IPv4 path. nginx still serves 53,496 requests/s (50,884–55,636) with GSO enabled.
This puts nginx at 2.39 times the parent on the median paired trial with that client.
nginx packs fewer datagrams per response at the shared ceiling and uses GSO for almost
all of them. It issues one send call per four requests, compared with 0.64 calls per request
for the parent. Reducing per-datagram work and improving GSO grouping remain opportunities
on the separate QUIC send branch.
[Matched UDP payload trials](raw/matched-mtu/trials.jsonl) · [Matched UDP counts](raw/udp-matched-per-request.csv)

## Receive-side changes

QUIC extends a received ACK range in place when the next packet arrives.
Reordering can still bridge two ranges, while duplicate detection, ECN accounting and
the newest packet's ACK timestamp follow the same rules. HTTP/3 skips clearing the 16 KiB
receive scratch buffer and only looks up whether a particular stream is QPACK-blocked
when at least one field section is blocked. QUIC stores the first readable stream fragment
directly on the stream and allocates the queue when another fragment needs to wait.

| Experiment | Median paired ratio | Observed range | Faster pairs | Decision |
|:--|--:|--:|--:|:--|
| Extend ACK ranges in place | 1.009 | 0.991–1.033 | 7/9 | Retain |
| Skip HTTP/3 scratch clearing and empty QPACK checks | 1.016 | 1.005–1.027 | 9/9 | Retain |
| Allocate the QUIC receive queue on the second waiting fragment | 1.013 | 0.994–1.018 | 8/9 | Retain |
| Queue in-order STREAM payload without reassembly map | 1.006 | 0.990–1.025 | 5/9 | Drop |
| Decode contiguous HEADERS directly from the received span | 1.005 | 0.922–1.026 | 6/9 | Drop |
| Extend retired stream ID ranges in place | 1.000 | 0.991–1.074 | 4/9 | Drop |

Each experiment changes only the server. The load generator remains the parent binary.
The code changes are confined to receive processing. The send scheduler, writer and
packetization settings are the same as the parent.

| Final campaign server | Requests/s, median [range] | p50 (µs) | p99 (µs) | Server CPU (µs/request) |
|:--|--:|--:|--:|--:|
| PACE with all three changes | 23,133 [22,154–23,318] | 2,714 | 3,369 | 43.13 |
| PACE parent | 22,372 [22,083–22,714] | 2,813 | 3,435 | 44.48 |
| PACE v0.6.1 | 22,065 [19,679–23,950] | 2,919 | 3,568 | 45.10 |
| nginx | 60,454 [59,640–63,436] | 1,034 | 1,478 | 16.46 |

In the final nine rotations, the combined change was 3.4% faster than the parent
and 4.8% faster than v0.6.1 on the median trial pair. It won seven of nine pairs
against each. nginx still serves 2.61 times the candidate's median request rate.
A separate profile of the combined change attributed 4.39 µs/request to HTTP/3
framing, compared with 6.05 µs/request for the parent profile.
[Final trials](raw/final/trials.jsonl) · [Candidate profile](raw/final-record/stage-cpu.csv) ·
[Candidate UDP counts](raw/final-calls/udp-per-request.csv)

## Verification

The all-protocol `xmake test -P . -j 1 -v` run passed 37 targets on macOS arm64 with OpenSSL,
36 with AWS-LC, and 38 each on the NAS with epoll and io_uring. HTTP/3 and QUIC each passed
20 runs in all four configurations. NAS curl negotiated HTTP/3 on both backends. h3spec
was unavailable and privileged TUN checks were skipped. MinGW i386 and x86-64 compiled
and linked. clang-format and changed-line clang-tidy 22, the documentation and module
checks passed. All 216 raw trial histograms reproduce their summaries.

## Reproduce

Use GCC 14, xmake, Python 3.11 or newer, curl with HTTP/3, perf and nginx with HTTP/3.
From the controller, export the parent and release tag to fresh directories and transfer
the benchmark driver from this checkout. The following names match the driver's defaults.

```sh
git archive a9e62f36ec62c3f83cb678b495a30036c281e1f4 |
  nas.sh run 'mkdir -p p9-9-parent && tar -xf - -C p9-9-parent'
git archive v0.6.1 |
  nas.sh run 'mkdir -p p9-9-v061 && tar -xf - -C p9-9-v061'
tar -cf - benchmarks/results/http3-server-2026-12 |
  nas.sh run 'cd p9-9-parent && tar -xf -'
nas.sh sync "$PWD" p9-9-candidate
nas.sh build p9-9-v061 '
  dir=../p9-9-parent/benchmarks/results/http3-server-2026-12
  sh "$dir/build-release.sh" "$dir/release_peer.cpp"
'
for project in p9-9-parent p9-9-candidate; do
  nas.sh build "$project" '
    xmake f -P . -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/external \
      --tls=y --dns=y --quic=y --http2=y --http3=y --proxy=y --uring=y \
      --tests=y --examples=y --protocol_benchmarks=y -y &&
    xmake -P . -j 8 -y pace_external_peer
  '
done
nas.sh build p9-9-parent '
  gcc-14 -Wall -Wextra -Werror -O2 -shared -fPIC \
    benchmarks/results/http3-server-2026-12/udp_counts.c -ldl -o build/udp_counts.so
'
nas.sh bench p9-9-parent '
  set -e
  export PACE_IO_BACKEND=epoll
  script=benchmarks/results/http3-server-2026-12/run.py
  python3 "$script" build/repeat-baseline parent v061 nginx
  python3 "$script" build/repeat-stat parent v061 nginx --mode stat --trials 3 --seconds 4
  python3 "$script" build/repeat-profiles parent v061 nginx --mode record --trials 1 --seconds 4
  python3 "$script" build/repeat-calls parent v061 nginx --mode calls --trials 1 --seconds 4
  python3 "$script" build/repeat-final parent candidate v061 nginx \
    --server candidate=../p9-9-candidate/build/external/linux/x86_64/releasedbg/pace_external_peer
'
```

For the matched UDP payload experiment, build a separate parent client after setting
`local.max_udp = 1472;` with the other local transport parameters in
`connection_state::start` in `src/quic/transport/handshake.cpp`. Pass that binary with
`--client` to the same runner. Use fresh output directories and pass `--revision NAME=VALUE`
to identify each measured source revision. Use `summarize.py` in `pairs`, `profile`,
`stat` or `calls` mode on the corresponding raw directory to recompute the tables.
