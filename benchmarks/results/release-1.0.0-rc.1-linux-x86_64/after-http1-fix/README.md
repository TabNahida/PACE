# HTTP/1 per-request cost after rc.1

The rc.1 report found that a plain HTTP/1 handler used about 1.25 times 0.6.1's CPU per request on the Linux
benchmark host, and that static files and the cached proxy carried the same cost. This directory records where
that cost came from, the fix, and the measurements before and after it.

Host: the Linux benchmark host of this report (Debian 13, kernel 7.3.4, 16 vCPUs under KVM with `kvm-clock`, GCC
14.2.0). Builds: `releasedbg` of v0.6.1 (`old`), 1.0.0-rc.1 plus the gateway cache-hit fix (`new`, main at
`e02d526d`) and the same tree with this fix (`fix`), each configured with
`--tls=y --benchmarks=y --protocol_benchmarks=y` ([nas/nasbuild.sh](nas/nasbuild.sh)). Every frontend runs one
worker on the epoll backend pinned to CPU 2; the load generator (`pace_http_load` from `new`, 32 connections,
5,000 requests each after 200 warm-up requests, 4 KiB bodies) runs on CPU 11. The cached proxy's origin is a
`new` plain handler on CPUs 6–7.

## Where the cost was

`perf stat` per request, plain handler (`origin` mode), [nas/ipr.sh](nas/ipr.sh):

| | 0.6.1 | rc.1 |
|:--|--:|--:|
| User instructions | 17,270–17,830 | 19,240 |
| Kernel instructions | 14,650–14,990 | 15,250–15,440 |
| TCP segments in (both ends, loopback) | 2.02 | 2.02 |
| `recv` / `send` / `epoll_wait` calls ([earlier count](../after-fix/libc-calls.txt)) | 1 / 1 / 0.05 | 1 / 1 / 0.05 |

rc.1 executed about 1,970 more user instructions per request; the socket traffic was identical. With the
hardware counters enabled, rc.1's user IPC also fell from about 0.97 to 0.7. That amplification is specific to
counting cycles in this guest; without counters, throughput showed rc.1 at 0.82–0.88 of 0.6.1, the gap the report
measured. An instruction profile ([nas/prof.sh](nas/prof.sh), `instructions:u`) attributed the increase to:

- **Handler dispatch.** The server called `handler::operator()(request)`, which passed the request by value to the
  router, which passed it by value to the route's handler, which moved it into the coroutine frame of
  `invoke_buffered` together with a `shared_from_this()` of the handler. Each layer moved a 6-string, 2-map request
  and destroyed the moved-from copy: about 2,500 instructions in `buffered_handler::call`, `request::request`,
  `request::~request`, `handler::operator()`, `route_request` and `invoke_buffered`, against about 1,800 for 0.6.1's
  `std::function` chain.
- **Clock reads.** The request and header deadlines each read `steady_clock` twice when they started, the request
  deadline read it again after the head and after the body, and every response armed and cancelled a write
  deadline timer with two more reads. About 1,000 instructions in `__vdso_clock_gettime` and `phase_deadline::start`;
  no clock read appears among 0.6.1's profiled functions.
- **Field checks.** `parse_framing` compared every field name with six names and validated the Host value, which
  0.6.1 did not, through `std::string_view::find` on a set of punctuation per character: about 680 instructions more.

malloc and free cost about 2,000 instructions less than in 0.6.1, thanks to the coroutine frame pool, which hid
part of the increase.

## The fix

- A server lends its handler and the request to the call. `handler_base::call` takes the request by reference and a
  `borrowed` flag; the HTTP/1 server and the HTTP/2 and HTTP/3 dispatch pass `borrowed`, because they keep the handler
  and the request alive until the response is back. A borrowed buffered handler refers to both from its coroutine
  frame instead of moving the request in and taking a reference to itself. `handler::operator()` and
  `router::operator()` still give the task its own request and handler, so a task outlives them as before; a new test
  checks that for a handler around a router with and without virtual hosts.
- The HTTP/1 server reads the clock once to start the request and header deadlines, does not recheck a deadline it
  has just started, checks the request deadline after the body only when it had to wait for body bytes, and keeps one
  write deadline per connection so its timer stays armed across responses.
- Field names are compared only with names of the same length, and token, URI and Host characters are looked up in
  tables.
- A static file cache hit is copied out of the cache through the proxy's lookup instead of `get_copy()`'s wrapper.

## Results

Instructions per request ([instructions.txt](instructions.txt), [nas/modes2.sh](nas/modes2.sh), three rounds):

| Mode | 0.6.1 | rc.1 | fix | fix / 0.6.1 |
|:--|--:|--:|--:|--:|
| Plain handler, user | 16,606–17,144 | 18,498–18,652 | 16,277–16,281 | 0.95–0.98 |
| Static files, user | 22,266–23,310 | 24,450–25,132 | 21,645–22,150 | 0.94–0.97 |
| Cached proxy, user | 20,436–20,561 | 22,522–22,525 | 20,594–20,596 | 1.00–1.01 |
| Kernel, all modes | 14,185–14,685 | 14,275–14,739 | 14,059–14,667 | within 2% |

CPU per request from `task-clock`, five rounds per pass with the three builds rotated in each round, median of the
per-round ratios to 0.6.1 ([cpu-pass1.txt](cpu-pass1.txt), [cpu-pass2.txt](cpu-pass2.txt),
[cpu-pass3.txt](cpu-pass3.txt), [nas/modes.sh](nas/modes.sh)):

| Mode | rc.1 / 0.6.1 | fix / 0.6.1 |
|:--|:--|:--|
| Plain handler | 1.246, 1.329, 1.004 | 1.062, 0.985, 1.052 |
| Static files | 1.250, 1.116, 1.185 | 0.930, 1.079, 1.039 |
| Cached proxy | 1.132, 1.183, 1.187 | 1.033, 1.078, 1.009 |

Pass 1 measured the fix before its static-file change and before the dispatch took the request by reference; passes 2
and 3 and the instruction counts measured the final code (pass 2 still with the request passed as `request&&`, which
compiles to the same calls). This session's host was noisier than the report's: 0.6.1's own median moved from 14.3
to 18.0 µs per plain request between passes, and single rounds varied by up to 50%. The instruction counts do not
depend on that noise or on code layout. They put the fix at or below 0.6.1's work per request in every mode, so the
remaining CPU differences of up to 8% in single passes are within what this host resolves between builds.
