# paced, nginx and a Pingora proxy on Linux ARM64

With one frontend worker, the median throughput of paced using io_uring was
16.7% higher than nginx and 2.49 times the rate of the [Pingora peer](../../pingora/src/main.rs).
With epoll, paced was 4.7% ahead of nginx and their p99s were within 1 µs.
These results apply to this cleartext HTTP/1.1 workload inside one Linux VM.

[One worker](single.json) · [Four workers](four.json) · [Host parser control](hostname.json)
· [Recompute the tables](summarize.py)

## Virtual host and path dispatch

Each entry uses the median of five 30-second trials, including the median of
each trial's latency percentiles and CPU time per request. The memory column is
the **largest** sum of frontend process high-water RSS values across the five
trials. It includes shared pages multiple times for nginx's master and workers.
Client CPU is the fraction of one guest vCPU spent by the load generator.

| Workers | Frontend | Requests/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | Client CPU |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|
| 1 | paced-epoll | 149,204 | 147,768–151,507 | 208.8 | 302.9 | 384.7 | 6.70 | 8.0 | 52.3% |
| 1 | paced-io_uring | 166,212 | 164,271–168,167 | 183.2 | 267.7 | 338.3 | 5.98 | 8.1 | 54.8% |
| 1 | nginx | 142,480 | 139,756–144,278 | 217.8 | 295.3 | 385.1 | 7.02 | 19.6 | 50.7% |
| 1 | pingora | 66,674 | 66,241–66,898 | 479.6 | 620.5 | 763.5 | 14.99 | 14.9 | 35.2% |
| 4 | paced-epoll | 266,976 | 254,432–270,271 | 114.8 | 192.7 | 231.9 | 11.99 | 11.6 | 96.5% |
| 4 | paced-io_uring | 259,497 | 248,625–262,476 | 118.2 | 195.7 | 233.8 | 11.96 | 13.6 | 94.3% |
| 4 | nginx | 260,114 | 253,042–269,856 | 116.2 | 196.4 | 246.6 | 12.63 | 41.6 | 96.3% |
| 4 | pingora | 167,923 | 159,911–170,431 | 188.4 | 274.7 | 313.8 | 22.23 | 18.2 | 82.5% |

All 40 timed trials completed with **220,873,952** validated requests and zero
observed response errors. Including warmup, origin counts matched the client
total for every trial. The largest imbalance was three requests.

At four workers, the paced epoll median exceeded nginx by 2.6% and the
io_uring median was 0.2% lower. The throughput ranges overlap, both PACE modes
and nginx used over 94% of the load CPU, and all three improved in later runs.
This experiment does not establish a clear four-worker winner among them.

### Two-client check

In a [separate short test](dual.json), each of two client processes ran
16 connections on its own vCPU (7 and 8). Each origin used one worker on
its own vCPU (4 and 5). This used the updated paced build from the parser
control and the same nginx, Pingora, origin and load binaries from the main runs.
No client exceeded 73% and neither origin exceeded 79% of a vCPU.
Across five rotating three-second trials, median combined throughput was
288,130 req/s for paced epoll, 280,088 for nginx, 278,105 for paced io_uring
and 176,158 for Pingora. The elapsed time covers both clients from the
first start signal to the last completion barrier. The client percentiles
are recorded separately. This check also changed the origin layout and
measurement interval, so the gain cannot be attributed to the client alone.

## What was measured

- Ubuntu 26.04.1 LTS, Linux 7.0.0-38-generic, aarch64, 9 vCPUs and 6 GiB RAM
  under Lima on an Apple M6. CPU affinity inside the guest used CPU 0 or 0–3
  for the frontend, 4–5 and 6–7 for two separate two-worker PACE epoll origins,
  and CPU 8 for the load generator. The host scheduled the vCPUs. The four
  workers share one affinity mask. TCP traffic stayed on guest loopback.
- PACE release C++20 with GCC 15.2.0, xmake 3.0.7, throughput profile, toml++
  3.4.0 and xmake liburing 2.12. TLS, HTTP/2 and HTTP/3 disabled. Ubuntu nginx
  1.28.3 and [Pingora 0.9.1](../../pingora/Cargo.toml) built with Rust 1.97.1
  and [locked dependencies](../../pingora/Cargo.lock). Pingora is a framework.
  The measurements describe this small proxy with a shared round-robin counter.
- The [runner](https://github.com/TabNahida/PACE/blob/v1.4.1/scripts/run_gateway_benchmarks.py) started fresh processes
  and rotated the four frontends by one position each round. It probed an
  unmatched Host for 404, checked PACE's actual ring or epoll descriptors
  and verified both origins' worker backends before accepting a trial.
  Host matching is equivalent for the requests used here. The Rust peer
  only compares the Host with localhost and checks the leading slash.
- [Load generator](../../http_load.cpp) with 32 persistent connections and
  one outstanding request per connection. Each connection warmed up with
  200 requests before the CPU snapshots and timed phase. The client sent
  `GET /data.bin` with `Host: localhost`, checked HTTP/1.1 200, Content-Length
  4096, absence of Transfer-Encoding and every byte of the response. Each
  connection drained its last response. CPU snapshots exclude latency sorting.
  Timings include client scheduling and validation. The closed-loop clients
  offered different rates to each proxy, so p99 is not a fixed-rate comparison.
- No response caching or access logs. Both [origins](../../http_gateway.cpp)
  count only requests to the payload route. The runner rejects any trial
  where either origin is unused or their sum differs from completed requests
  plus warmup. All frontends use HTTP/1.1 keep-alive upstreams. The idle limits
  of 256 apply per upstream per worker for paced, per upstream group per worker
  for nginx and to the configured Pingora pool. nginx buffers responses and
  disables upstream retries. Pingora allows one attempt. PACE can retry a
  stale pooled GET before receiving response bytes. Header processing,
  buffering and pool implementations differ. Reuse rates and wire header
  sizes were not instrumented.
- All resource counters refer to frontend processes only. A separate short
  direct-origin check with 32 connections reached 358,677 requests/s at
  approximately one full client CPU. This check cannot establish headroom for
  every four-worker run. A multi-client test on dedicated hardware would be
  needed to estimate frontend saturation and scaling.

## Host parser control

This separate Linux test used the updated paced program with one epoll worker.
Only [src/http/url.hpp](../../../src/http/url.hpp) changed between the two
builds, using the header from `4e1653e8` and the one from `ad8d9358`. The
runner alternated order in five pairs, with a three-second timed phase per
trial. The new parser avoids throwing and catching an exception when a
normal domain name is classified. No DNS lookups were involved.

Throughput rose 37.5% and p99 fell 28.7%. The new parser won each pair.
These shorter runs are independent of the 30-second frontend comparison.

| Workers | Header | Requests/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | Client CPU |
|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|
| 1 | before | 115,689 | 114,449–116,505 | 263.4 | 372.2 | 403.1 | 8.67 | 7.8 | 37.6% |
| 1 | after | 159,067 | 154,837–160,537 | 200.3 | 261.0 | 287.3 | 6.29 | 7.6 | 52.6% |

## Reproduce

These commands need the [archived scripts](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/paced-linux-2026-12-19/README.md) and a separate Linux checkout containing `paced`. The VM was built from a
source export based on `ad8d9358`, so its JSON records no Git revision. Each
main result includes source and binary SHA-256 hashes and exact generated
configurations. The [snapshot patch](measured.patch) restores the measured
`apps/paced/main.cpp` before the request-only body limit correction, optional
stream and tunnel lifetime limits and static file options were added. None of
these options were enabled in the measured configuration. Apply the patch
only in a disposable copy when reproducing the original runs.

```sh
report=benchmarks/results/paced-linux-2026-12-19
git apply "$report/measured.patch"
xmake f -m release --tests=n --examples=n --protocol_benchmarks=y --paced=y --uring=y -y
for target in paced pace_http_gateway pace_http_load; do
    xmake build -j5 "$target"
done
cargo build --manifest-path benchmarks/pingora/Cargo.toml --release --locked
bin=build/linux/arm64/release
for workers in 1 4; do
    python3 scripts/run_gateway_benchmarks.py \
        --pace "$bin/pace_http_gateway" --load "$bin/pace_http_load" --paced "$bin/paced" \
        --nginx "$(command -v nginx)" --pingora benchmarks/pingora/target/release/pingora-peer \
        --backends paced-epoll,paced-io_uring,nginx,pingora --scenarios proxy_site \
        --frontend-cpus 0,1,2,3 --origin-cpus 4,5 6,7 --load-cpus 8 \
        --workers "$workers" --seconds 30 --repeats 5 --output "repeat-$workers.json"
done
git apply -R "$report/measured.patch"
```

For the [parser comparison](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/paced-linux-2026-12-19/hostname.py), start with the updated paced source
and the same build configuration. Run the following in the disposable checkout.

```sh
cp src/http/url.hpp after.hpp
git show 4e1653e8:src/http/url.hpp > src/http/url.hpp
xmake build -r -j5 paced
cp "$bin/paced" paced.before
cp after.hpp src/http/url.hpp
xmake build -r -j5 paced
python3 "$report/hostname.py" --before ./paced.before --after "$bin/paced" \
    --pace "$bin/pace_http_gateway" --load "$bin/pace_http_load" \
    --frontend-cpus 0 --origin-cpus 4,5 6,7 --load-cpus 8 --output repeat-hostname.json
python3 "$report/summarize.py" "$PWD/repeat-1.json" "$PWD/repeat-4.json" "$PWD/repeat-hostname.json"
```

For the two-client check, retain the updated program and the same origin and
load binaries. The client port assignments and starting order are managed by
the [diagnostic runner](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/paced-linux-2026-12-19/dual.py).

```sh
python3 "$report/dual.py" --pace "$bin/pace_http_gateway" --load "$bin/pace_http_load" \
    --paced "$bin/paced" --nginx "$(command -v nginx)" \
    --pingora benchmarks/pingora/target/release/pingora-peer --output repeat-dual.json
```
