# HTTP gateway CPU cost, December 2026

[简体中文](README.zh.md) · [Initial profiles](raw/initial-profile) · [Previous gateway comparison](../quic-throughput-2026-12/README.md#http-gateway)

## Diagnosis

The frontend is the only binary that changes between PACE variants. Every trial uses the same load
generator and two PACE origins with two epoll workers each. The client validates 4 KiB bodies byte
for byte. There are 32 keep-alive connections, with 200 warmup requests and one outstanding GET per
connection. The profile attaches to the frontend after warmup and stops after the timed load. The
initial comparison rebuilds the parent `e618836` and the `v0.6.1` tag (`3ea9740`) on the same
Debian 13 KVM host with GCC 14.2.0 and 16 Xeon E5-2683 v4 vCPUs.

The one-worker epoll sampling trials attribute the largest CPU increase to sends. The parent
used 71.6 µs of frontend CPU per validated request, versus 56.0 µs in the tag build, during those
two recording trials. Four workers used 58.5 and 48.3 µs, respectively. The estimates below
multiply each stage's fraction of sampled cycles by the frontend CPU measured in the same trial.
Each sample contributes to one row. Inlined frames, ambiguous callers, and kernels reached through
a syscall limit how precisely this can attribute a cost.

| Stage | 1 worker v0.6.1 | 1 worker parent | 4 workers v0.6.1 | 4 workers parent |
|:--|--:|--:|--:|--:|
| TCP sends | 20.84 | 28.50 | 17.08 | 21.98 |
| TCP receives | 2.86 | 3.03 | 2.47 | 2.58 |
| Poll and readiness syscalls | 5.66 | 6.06 | 6.45 | 6.80 |
| HTTP/1 parsing | 4.75 | 5.43 | 3.75 | 4.14 |
| Routing and policy | 1.94 | 3.47 | 2.04 | 3.22 |
| Upstream exchange and pooling | 0.92 | 1.09 | 0.79 | 0.94 |
| Forwarding and TCP userspace | 1.98 | 5.32 | 1.83 | 4.74 |
| Header copies and serialization | 2.84 | 3.25 | 2.41 | 2.56 |
| Allocation and release | 5.08 | 5.79 | 3.41 | 3.59 |
| Identified coroutine frame allocation and release | — | 0.61 | — | 0.29 |
| Timers and cancellation | 4.09 | 4.83 | 3.06 | 3.67 |

All values are estimated CPU µs per validated request. Tagged v0.6.1 uses ordinary allocation
for coroutine frames, which can appear in the generic allocation and release row. The warm
workload has very little connection setup. Its accept and connect call counts are reported in
the independent call-count diagnostic.

The tag serialized the final HTTP/1 head and body together. The streaming-handler adapter in the
parent made two downstream writes even after fully buffering the upstream reply. It also added
work between parsing the request and sending the reply. The candidate lets the HTTP/1 adapter
encode and submit a complete buffered reply in one write when it has no trailers. The adapter
still handles informational responses before the final write and preserves framing, limits and
write deadlines. The multiplexed and trailer-bearing response paths keep the streaming writer.

`perf stat` collected task-clock, cycles, instructions, context switches, migrations and page faults
in two separate rotating trials per frontend and worker count. `perf record -g` collected cycles
in an additional trial. Use throughput from the uninstrumented runs. The local host's scheduling
variation is visible in the raw trials. [Samples, counters and stage estimates](raw/initial-profile)

The separate call-count run confirmed exactly three TCP send attempts per validated request in the
parent and two in both the tag and candidate, at one and four workers. All three made around two
receive attempts per request. No accept or connect was called during the timed window. At one
worker the parent, tag and candidate made 3.15, 3.15 and 3.35 `epoll_ctl` calls per request. At
four workers they made 3.95, 3.98 and 4.03, respectively. These numbers isolate the extra send from
the common receive and readiness costs. [Raw libc call counts](raw/call-counts)

## Paired screening

The first screen made only the buffered-write change. Three pairs per backend and worker count
used 3,000 timed requests per connection. Against the parent, the combined-write build's median
CPU per request was 62.50 vs 62.81 µs at one epoll worker and 55.62 vs 58.44 µs at four. With
io_uring it was 40.31 vs 44.27 µs and 45.42 vs 55.00 µs. Rates varied across the pairs.
[epoll trials](raw/coalesce-epoll.json) · [io_uring trials](raw/coalesce-io_uring.json)

The second screen also skips connection-option allocations for the usual keep-alive request and
defers upstream retry bookkeeping until an acquisition actually has to try another candidate.
Against its own rotating parent trials, frontend CPU fell from 64.17 to 58.54 µs at one epoll worker
and from 57.71 to 52.08 µs at four. The io_uring figures were 44.58 to 39.17 and 57.40 to 45.31 µs.
The median of the paired throughput ratios moved by +10.9%, −6.7%, +14.1%, and +12.3%, respectively.
At four epoll workers, the candidate and parent rate distributions overlapped.
[epoll trials](raw/allocations-epoll.json) · [io_uring trials](raw/allocations-io_uring.json)

## Final comparison

Five rotating trials per frontend and worker count used 5,000 timed requests per connection.
All 60 trials passed backend and response validation, yielding 9.6 million timed responses.
All frontend resource snapshots passed the process identity and completeness checks.

| Backend | Workers | v0.6.1 req/s | Candidate req/s | nginx 1.26.3 req/s | CPU µs/req, v0.6.1 → candidate |
|:--|--:|--:|--:|--:|--:|
| epoll | 1 | 17,735 (15,819–19,474) | 17,237 (16,244–18,590) | 30,854 (28,195–33,167) | 56.44 → 58.00 |
| epoll | 4 | 54,481 (52,724–74,738) | 57,670 (53,347–60,356) | 87,537 (71,335–94,411) | 49.06 → 53.81 |
| io_uring | 1 | 19,628 (18,956–21,339) | 26,829 (24,993–26,965) | 31,931 (25,410–32,624) | 50.94 → 37.31 |
| io_uring | 4 | 71,815 (50,044–75,660) | 79,253 (66,222–81,021) | 87,566 (59,906–92,316) | 46.56 → 43.62 |

Throughput is the median and min–max range. CPU is the median of frontend CPU time per
validated request. The io_uring comparison uses readiness on v0.6.1 and socket completions
on the candidate. nginx uses the same configuration in both sweeps. The median paired
throughput ratios versus v0.6.1 were +4.8% and −2.1% on epoll, and +34.6% and +7.4% on
io_uring. The epoll ranges overlap and the candidate still uses 2.8% and 9.7% more CPU
than the tag, so the data does not establish parity at both worker counts.
[epoll trials](raw/final-epoll.json) · [io_uring trials](raw/final-io_uring.json)

The final epoll call graphs still show more userspace forwarding work around the streaming adapter.
Estimated forwarding CPU was 4.27 vs 1.87 µs per request at one worker and 4.17 vs 2.10 µs at four
(candidate vs tag). TCP send CPU was much closer after coalescing, at 20.72 vs 20.29 µs and
19.91 vs 18.95 µs. Routing and the four-worker serialization path added smaller costs. The
candidate's generic allocation and release cost was slightly lower in both recordings. The remaining increase comes mainly from userspace protocol handling. The independent
call-count run recorded two sends per request with both versions on established connections. [Final call graphs, counters and stage estimates](raw/final-profile)

## Verification

The all-protocol `xmake test -P . -j 1 -v` runs passed 38/38 targets each on Linux epoll and
io_uring, 37/37 on macOS arm64 with OpenSSL, and 36/36 with AWS-LC. The separate gateway
acceptance filter passed all six cases on each configuration. MinGW i386 and x86_64 compiled
and linked. Changed-line clang-tidy 22, clang-format 22, documentation and module generation
checks passed, along with all 58 Python tests.

## Reproduce

Build the tag, parent and candidate in separate source trees with the same compiler and
`xmake f -P . -m releasedbg -o build/releasedbg --tls=y --dns=y --quic=y --http2=y --http3=y
--uring=y --protocol_benchmarks=y -y`. The tag also takes `--quic_backend=ngtcp2`. Copy
[the worker-reporting benchmark source](../../http_gateway.cpp) into the tag and parent trees.
In the tag copy, change its first include to `<pace/http.hpp>`. Build `pace_http_gateway` in all
three trees and `pace_http_load` in the parent. Use `nas.sh build` for builds and `nas.sh bench`
for measurements. Set `TMPDIR` to a writable directory under the benchmark tree.

From the candidate source tree, use the same origin and load-generator binaries for each run.
Replace `$compare` with the tag or the parent gateway executable and `$backend` with `epoll` or
`io_uring`. The runner checks every PACE worker's effective backend, including the origins.

```sh
PACE_URING_MODE=completion python3 scripts/run_gateway_benchmarks.py \
  --pace "$candidate" --baseline "$compare" --baseline-backend "$backend" \
  --origin "$origin" --load "$load" --nginx /usr/sbin/nginx \
  --backends "$backend,baseline,nginx" --scenarios proxy --output "$trial_json"
```

For profiles, use [profile.py](profile.py) with `--variant parent "$parent" --variant release "$release"`
and the same `--origin` and `--load`. Add `--iterations 5000 --stat-repeats 2 --output "$profile_dir"`.
Run [profile_stages.py](profile_stages.py) on the completed directory. For the independent call counts,
build [frontend_calls.c](frontend_calls.c) with `cc -std=c11 -O2 -shared -fPIC -o build/frontend_calls.so
frontend_calls.c -ldl` and pass `--calls-library build/frontend_calls.so --iterations 2500` to the
profile driver. Interposition counts libc call attempts, including EAGAIN, and the trace excludes
the origins and client. It is separate from the timing runs. Direct syscall tracepoints were
unavailable to the benchmark user.
