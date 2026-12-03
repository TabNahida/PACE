# Native QUIC throughput and HTTP gateway, December 2026

[简体中文](README.zh.md)

The release anchor is PACE v0.6.1 (`3ea97405948ed3e52a9c7a80cb3dc2eb6c3f027d`) with ngtcp2 1.26.0.
The original native comparison measured `9acc2e27ffb67687bd04ff2fc2e5d9846199393b` and the
paced-burst commit `e61883658297430b2d0f67084ec742e562787087`. The send-path follow-up is reported
separately below. The hosts were the Debian 13 KVM guest with 16 Xeon E5-2683 v4 vCPUs and 31 GiB RAM
(GCC 14.2, Linux 7.3.4), and the Apple M6 arm64 Mac (Apple Clang 21). Both QUIC comparisons used
release builds with OpenSSL. [Linux binaries and tool versions](raw/linux/builds.txt) · [macOS binary hashes](raw/macos/binaries.sha256)

## QUIC transport

The two IPv4 loopback peers share one reactor and one thread. The bulk probe validates a 1 MiB warmup
and a 32 MiB transfer in 16 KiB writes. The sender waits for the receiver's confirmation in the timed
interval. The latency probe times 1,024 exchanges with a 64-byte request and a one-byte response after
32 warmup exchanges. Values are medians and observed min–max over nine alternating trials.
[Linux trials](raw/linux/trials.jsonl) · [macOS trials](raw/macos/trials.jsonl)

| Host and engine | Bulk MiB/s (min–max) | RTT p50 µs (min–max) | RTT p99 µs (min–max) |
|:--|--:|--:|--:|
| Linux epoll, 0.6.1 | 120.4 (108.8–124.2) | 50.7 (48.1–53.4) | 116.5 (92.1–126.8) |
| Linux epoll, parent, single | 64.0 (55.5–67.5) | 50.2 (46.7–52.6) | 84.4 (67.7–101.2) |
| Linux epoll, candidate, single | 100.9 (97.0–105.7) | 50.1 (46.8–53.6) | 77.0 (71.6–107.8) |
| Linux epoll, parent, UDP offload | 68.1 (63.9–70.7) | 52.9 (48.3–54.6) | 88.2 (81.2–98.7) |
| Linux epoll, candidate, UDP offload | 125.0 (114.9–128.1) | 51.8 (49.1–57.2) | 86.2 (74.9–110.3) |
| macOS, 0.6.1 | 217.9 (209.3–219.6) | 52.5 (52.4–53.8) | 76.9 (74.2–80.1) |
| macOS, native parent | 131.8 (123.4–136.0) | 61.3 (61.3–61.4) | 74.6 (68.3–294.3) |
| macOS, native candidate | 237.0 (234.1–239.9) | 61.3 (61.3–62.7) | 74.7 (70.6–76.0) |

The Linux default combines epoll with UDP batching and GSO/GRO where available. It gained 84% and
reached the tag's 120.4 MiB/s same-session median and its archived 121.5 MiB/s result. Forced
per-datagram I/O gained 58% and remains 16% below the same-session tag. macOS gained 80% and
passed the tag's bulk median by 9%. The Mac's native 64-byte p50 remains about 9 µs above the tag.
[Archived Linux I/O comparison](../linux-io-2026-12/README.md)

A 25-trial Linux confirmation on the parent and the scoped pacing prototype found p99 medians of
84.9 and 85.6 µs for single datagrams and 90.1 and 90.8 µs with offload. The per-trial ranges
overlapped. The nine-trial confirmation on the shipping code reported lower p99 medians in both modes.
The broader prototype applied the new accounting to single packets as well. In the same 25-trial
session its p99 was 90.3 µs for single datagrams and 98.0 µs with offload. The candidate uses the
previous pacing calculation for a lone queued frame. [Latency screening](raw/linux/scoped-latency.jsonl)

## Paced send follow-up

Three revisions moved accounting to socket handoff. That design was dropped after successive reviews
found new defects in write retries, packet-number history, and path retirement. This follow-up starts
from `e618836` and retains its asynchronous writer. It limits the protected 1-RTT data awaiting UDP
on each path, checks final packet sizes, and releases recovery credit after a definitive local rejection.

The same bulk and 64-byte latency workloads were run against freshly built OpenSSL release binaries.
Each comparison alternated the variant order over nine trials. The throughput gate uses the median
of the per-trial throughput ratios against `e618836`. The Linux offload median also has to reach the
same-session v0.6.1 median.

| Host and build | Bulk MiB/s (min–max) | RTT p50 µs (min–max) | RTT p99 µs (min–max) |
|:--|--:|--:|--:|
| Linux epoll, v0.6.1 | 114.4 (110.0–119.4) | 51.0 (49.4–59.0) | 115.2 (107.3–125.1) |
| Linux single, e618836 | 97.7 (94.9–99.4) | 52.8 (47.0–54.0) | 92.5 (86.8–105.4) |
| Linux single, follow-up | 101.7 (88.0–106.5) | 41.0 (38.5–45.6) | 83.5 (79.0–97.7) |
| Linux offload, e618836 | 119.0 (114.5–123.8) | 55.1 (49.3–57.1) | 100.1 (88.5–109.3) |
| Linux offload, follow-up | 129.8 (117.1–142.1) | 45.6 (42.9–50.0) | 97.0 (84.7–102.8) |
| macOS, v0.6.1 | 216.9 (209.7–217.9) | 52.1 (51.8–53.4) | 76.0 (68.0–82.8) |
| macOS, e618836 | 238.7 (229.9–241.5) | 61.3 (61.3–62.7) | 74.7 (73.3–112.0) |
| macOS, follow-up | 229.7 (216.4–234.5) | 61.3 (61.3–62.7) | 82.8 (73.3–108.0) |

The median paired throughput ratios were 1.041 for Linux single, 1.078 for Linux offload, and 0.962 for macOS.
All three cleared 0.95, and the Linux offload median reached 129.8 MiB/s against the release's 114.4 MiB/s.
The macOS p99 rose from 74.7 to 82.8 µs.
[Linux raw trials](raw/paced-send/linux.jsonl) · [macOS raw trials](raw/paced-send/macos.jsonl) · [Linux builds](raw/paced-send/linux-builds.txt) · [macOS builds](raw/paced-send/macos-builds.txt)

## Send-path review fixes against `3043b20`

The review fixes retain enqueue-time accounting. Each UDP binding has a separate writer. Recovery retains probes
until admission, and native UDP rechecks congestion before submitting a datagram. The comparison used OpenSSL
release builds and the same workloads as above. Each pair ran both binaries in alternating order. The change
columns show the median of the per-trial ratios. The Linux runs in the table pinned both binaries to CPU 4 with
`taskset -c 4`. The macOS runs used the default scheduler.

| Mode, 21 pairs each | Bulk MiB/s, base → candidate | Paired bulk change | RTT p50 µs, base → candidate | Paired p50 change | RTT p99 µs, base → candidate | Paired p99 change |
|:--|--:|--:|--:|--:|--:|--:|
| Linux epoll single | 104.66 → 104.01 | +0.48% | 41.98 → 42.54 | −0.06% | 78.92 → 82.69 | +0.07% |
| Linux epoll offload | 136.31 → 137.39 | −1.48% | 46.63 → 46.53 | +2.47% | 84.66 → 84.13 | +0.45% |
| macOS arm64 | 219.02 → 219.37 | −0.16% | 61.33 → 61.33 | 0.00% | 84.71 → 86.63 | +2.60% |

All three modes met the paired 3% limit for bulk and both RTT percentiles. Linux offload reached 137.39 MiB/s
against the same-session v0.6.1 median of 118.65 MiB/s.
[Linux trials](raw/review-fixes/linux-pinned.jsonl) · [macOS trials](raw/review-fixes/macos.jsonl) ·
[Build hashes](raw/review-fixes/builds.txt)

Before deferring allocation of PTO state, 21 unpinned Linux pairs passed the bulk gate. Single-datagram p99 rose
3.42%, and offload p50/p99 rose 3.86%/3.21%. The first pinned run left single-datagram p99 3.07% higher. We
then allocated deferred PTO state only when needed and skipped probe processing in ordinary flushes. The first
macOS attempt on that build ran under higher host load, with the baseline falling to 142.75 MiB/s. Its paired bulk
change was −6.51%. The table uses a repeat after local build and test jobs had finished.
[Earlier Linux unpinned trials](raw/review-fixes/linux-unpinned.jsonl) ·
[Earlier Linux pinned trials](raw/review-fixes/linux-before-tuning-pinned.jsonl) ·
[Earlier macOS trials](raw/review-fixes/macos-before-tuning.jsonl) ·
[macOS trials under load](raw/review-fixes/macos-loaded.jsonl)

## Linux profiles and packet counts

`perf stat` accounts for both endpoints, setup, warmup and the transfer. CPU values below divide
each of the five runs by 33 MiB of application bulk payload. The call counts come from separate
instrumented runs using [libc interposition](linux_calls.c). They include attempted UDP and epoll calls
in both directions, including would-block results. The size histogram counts transmitted UDP payloads
after expanding GSO segments. `perf trace` was blocked by the host's tracefs permissions.
[Counter trials](raw/perf/stat-trials.jsonl) · [Packet histograms](raw/perf)

| Linux epoll variant | CPU ms/MiB | Cycles/byte | Instructions/byte | Counted calls/MiB | epoll waits/MiB | UDP packets/MiB | Most frequent UDP size |
|:--|--:|--:|--:|--:|--:|--:|--:|
| 0.6.1 | 8.95 | 24.23 | 32.55 | 2,027 | 35 | 941 | 1,200 B |
| Parent, single | 17.00 | 46.44 | 50.15 | 2,712 | 388 | 967 | 1,447 B |
| Parent, offload | 17.25 | 45.99 | 45.58 | 2,381 | 388 | 971 | 1,447 B |
| Candidate, single | 11.30 | 30.25 | 42.29 | 1,696 | 51 | 797 | 1,447 B |
| Candidate, offload | 9.08 | 24.62 | 36.47 | 496 | 51 | 801 | 1,447 B |

The parent used about 91% of a core, compared with about 99% for 0.6.1. Its larger STREAM
datagrams were offset by roughly 6,400 application ACK-only packets per transfer. The tag wrapped
ngtcp2 with a 1,200-byte send limit and PMTU discovery disabled. The native path searched up to
1,472 bytes on IPv4, with space reserved for packet and frame headers.

The next table gives sample-weighted cycle shares from `perf record -g` on symbolized
`releasedbg` builds. Each sample is assigned to the nearest recognized frame by
[the grouping script](profile_stages.py). Inlining and unwinding affect the estimates. The remaining
cycles include workload validation, setup and unattributed kernel or userspace work.
[Raw stacks](raw/perf) · [Stage counts](raw/perf/stages.csv)

| Operation | 0.6.1 | Parent single | Candidate single | Candidate offload |
|:--|--:|--:|--:|--:|
| UDP syscalls | 34.5% | 25.7% | 26.4% | 21.0% |
| UDP userspace | 0.4% | 10.4% | 9.5% | 7.9% |
| Crypto, including fixed-bit greasing | 22.9% | 24.3% | 26.0% | 30.7% |
| Packet construction and parsing | 12.9% | 11.6% | 9.9% | 13.6% |
| ACK and loss processing | 4.8% | 2.0% | 2.2% | 1.5% |
| Congestion control and pacing | <0.1% | 0.2% | <0.1% | 0.3% |
| Stream and flow control | 4.0% | 3.2% | 2.6% | 3.4% |
| Timers and reactor | 2.0% | 5.9% | 3.9% | 4.2% |

The original pacer repeatedly returned to the reactor after short flights. In the counter build,
pacing gated about 25,300 application flush attempts, and the congestion window gated zero.
The maximum observed native window was 35.7 MB with under 17 KiB in flight in the sampled runs.
Congestion computation itself used very few cycles. Queued bursts now use the same timestamp for
pacing eligibility and charging. Packet protection time therefore leaves the burst credit intact.
The credit is bounded by the initial congestion window and every paced send still passes the live
congestion check. Recovery keeps each packet's own send timestamp. Larger flights reduce reactor turns
and ACK traffic, and give GSO/GRO enough packets to amortize socket calls. The candidate's forced
single-packet mode still uses 25% more cycles per byte than the release. Its userspace UDP path
and packet protection consume more sampled cycles than the tag even with fewer kernel calls.
[Counter trials](raw/diagnostics) · [QUIC pacing guidance](https://www.rfc-editor.org/rfc/rfc9002.html#section-7.7)

Both engines start with 256 KiB per stream, 4 MiB per connection and CUBIC. Native PACE replenishes
a half-consumed receive window. Consecutive updates within two RTTs can double its size up to
1 MiB per stream or 16 MiB per connection. The v0.6.1 adapter leaves ngtcp2's receive-window
auto-tuning off. It extends the advertised limits on reads, and ngtcp2 emits `MAX_DATA` and
`MAX_STREAM_DATA` after more than a quarter-window of new credit. Counters on the native parent
showed about 250 stream-credit waits per transfer, zero connection-credit waits and about 12,400
waits at the local stream send-buffer limit. A prototype quadrupled both initial windows and
their associated buffer limits. Its median fell from 64.0 to 56.5 MiB/s in seven paired trials.
The shipped windows remain 256 KiB and 4 MiB. [Window trials](raw/linux/windows.jsonl) · [ngtcp2 credit rules](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_conn.c#L3051)

Both engines use a two-packet ACK threshold. The native parent permits up to
25 ms for a lone in-order ack-eliciting packet. ngtcp2 uses up to one eighth of its smoothed RTT,
capped by the advertised ACK delay. No native bulk ACK-only packet in the counter runs was sent
by expiry of the lone-packet ACK delay. The difference in ACKs per MiB primarily followed flight
size and reactor scheduling. [ngtcp2 defaults](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_settings.c#L29) · [ngtcp2 ACK delay](https://github.com/ngtcp2/ngtcp2/blob/v1.26.0/lib/ngtcp2_conn.c#L1752)

Extra idle credit alone left Linux offload bulk near 67 MiB/s and reduced single-datagram bulk from
65.2 to 60.5 MiB/s in its initial screen. The gain required applying the same credit timestamp
to each packet in the queue. The Mac screens for a lower RTT floor and fewer allocations had
overlapping ranges with the parent. These changes were dropped.
[Credit-only Linux trials](raw/linux/pacing-credit-trials.jsonl) · [Mac screening trials](raw/macos)

## HTTP gateway

The full baseline runner passed all 120 trials and validated 19.2 million measured responses.
Each case uses 32 keep-alive connections, 4 KiB bodies, 200 warmup requests and 5,000 timed requests
per connection. The matrix rotates epoll, io_uring and nginx across four scenarios and one or four
gateway workers. Two identical PACE origins serve the proxy cases. The origins use epoll and two
workers each. The existing GCC request-head fix in `235b162` was already present on the measured
branch. The gateway and origin both passed warmup, and the benchmark also runs from a source
archive without Git metadata. [Complete matrix and manifest](raw/gateway)

| Uncached proxy | PACE epoll requests/s | PACE io_uring requests/s | nginx 1.26.3 requests/s |
|:--|--:|--:|--:|
| 1 worker | 15,059 (14,623–16,442) | 22,718 (21,347–23,162) | 31,757 (30,276–32,381) |
| 4 workers | 49,336 (40,022–54,685) | 53,675 (52,297–64,989) | 91,477 (61,833–94,558) |

A second sweep paired the current epoll gateway with a rebuilt 0.6.1 epoll gateway and nginx, using
the same current PACE origins and load-generator binary. At one worker the current and release PACE
medians were 15,390 and 19,661 requests/s. At four workers they were 45,513 and 73,635. The current
front end used about 28% more CPU per validated request in both cases (64.9 vs 50.8 µs at one worker,
61.4 vs 48.0 µs at four). This locates the additional CPU cost in the front end with origins held
fixed. The sweep did not isolate an individual HTTP function. [Paired proxy trials](raw/gateway/paired-proxy.json)

## Reproduce

For the follow-up, build the v0.6.1 archive, `e618836`, and the follow-up source using the settings
below. Pass `e618836` as the parent and the follow-up as the candidate in the alternating driver.
On macOS use the three source and binary pairs without mode fields. Add `--workload bulk` and
`--workload latency` to run separate alternating blocks.

For the original comparison, build the v0.6.1 archive, `9acc2e2`, and `e618836`. Use the release
configuration with `--tls=y --dns=y --quic=y --http2=y --http3=y --protocol_benchmarks=y`, and
`--uring=y` on Linux. Add `--quic_backend=ngtcp2` to the release-tag build. The
[macOS adapter](macos-v0.6.1.patch) enables the old probe and changes its RSS reporting on
macOS. Apply the same benchmark portability changes to the native parent on macOS.
Run Linux builds with `nas.sh build` and Linux measurements with `nas.sh bench`.

With each variant's source and binary path, run [the alternating driver](compare.py).
Set `PACE_IO_BACKEND=epoll` on Linux, use `single` for the tag, and run both `single` and `offload`
for the native builds. Omit the last field on macOS. Run the following commands from the source tree
to capture the additional Linux diagnostics. Build the probe in `releasedbg` for symbolized stacks.
Apply [the diagnostic counters](diagnose.py) to a separate copy of the native parent, or
[the larger-window patch](larger-windows.patch) for the independent flow-control screening.

```sh
PACE_IO_BACKEND=epoll python3 "$report/compare.py" --repeats 9 \
    "release,$release_source,$release_bin,single" "parent,$parent_source,$parent_bin,single" \
    "candidate,$candidate_source,$candidate_bin,single" "parent-offload,$parent_source,$parent_bin,offload" \
    "candidate-offload,$candidate_source,$candidate_bin,offload"
cc -shared -fPIC -O2 -o build/linux_calls.so "$report/linux_calls.c" -ldl
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single LD_PRELOAD="$PWD/build/linux_calls.so" "$bin" bulk
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single perf stat -x, \
    -e task-clock,cycles,instructions,context-switches,cpu-migrations,page-faults -- "$bin" bulk
PACE_IO_BACKEND=epoll PACE_QUIC_UDP=single perf record -F 1999 -g --call-graph dwarf,4096 \
    -o build/quic.data -- "$symbolized_bin" bulk
perf script -F period,ip,sym,dso -i build/quic.data > build/quic.samples
python3 "$report/profile_stages.py" build/quic.samples
TMPDIR="$PWD/build/tmp" python3 scripts/run_baseline.py --source . --build-dir build/release \
    --output build/gateway --label "Debian 13 KVM, GCC 14, native PACE" --suites http_gateway
```

Create the temporary directory before running the gateway suite. For the paired supplement run
`scripts/run_gateway_benchmarks.py` with the same current gateway and load generator, the rebuilt
0.6.1 binary via `--baseline`, and `--scenarios proxy --workers 1,4 --backends epoll,baseline,nginx`.

## Verification

The all-protocol `xmake test -P . -j 1 -v` runs passed 38/38 targets on Linux epoll and
io_uring, 37/37 on macOS OpenSSL and 36/36 on macOS AWS-LC. Each configuration passed 20 runs
of both the QUIC and HTTP/3 suites, including the QUIC loss-recovery and flow-control cases.
MinGW i386 and x86_64 compiled and linked the all-protocol build.

The Linux curl peer passed through HTTP/3, and the OpenSSL peer passed TLS 1.2 and TLS 1.3.
The rebuilt ngtcp2 peer exchanged the native test payload in both directions. Its test harness
uses [the same receipt protocol](adapt-release-interop.py) as the current harness. Neither host
had h3spec installed. Changed-line clang-tidy 22, clang-format 22, 52 Python runner tests, the
bilingual docs check and module generation passed. [Test results](raw/verification.json)
