# PACE 1.2.3 and Pingora 0.9.1 on macOS

The choice of PACE frontend changed the comparison. The HTTP/1-only gateway
served 1.83 times the requests per second of the [Pingora](https://github.com/cloudflare/pingora)
peer on this Mac. The multi-site frontend with Host dispatch reached only 33% of
the Pingora rate. Only the site case selects a virtual host. All response checks
passed. Each column shows the median of eight runs, including the median of
each run's latency percentiles.

| Path | Requests/s | Range (requests/s) | p50 (µs) | p95 (µs) | p99 (µs) |
|:--|--:|--:|--:|--:|--:|
| PACE `http1::app` | 129,281 | 120,125–133,158 | 235 | 348 | 420 |
| PACE `http::app` with `localhost` site | 23,218 | 22,573–24,520 | 1,292 | 1,888 | 2,170 |
| Pingora peer | 70,813 | 64,184–71,871 | 436 | 679 | 825 |
| Single origin, direct | 178,656 | 172,400–179,329 | 156 | 288 | 356 |

[All 32 trials, environment and hashes](trials.json) · [Runner](run.py) · [Rust peer](src/main.rs)

## Isolating the site cost

The HTTP/1 server checks the authority before admission and selects the streaming
route afterwards. Both pass through [site dispatch](../../../src/gateway/app.cpp).
For `Host: localhost`, [authority parsing](../../../src/http/router.cpp) calls
[parse_url](../../../src/http/url.hpp), which tries a numeric address and catches
an exception on a normal DNS name.

A separate [diagnostic patch](hostname.patch) only attempts numeric parsing for
bracketed hosts and strings containing only digits and dots. In [four alternating
pairs](paired.json) with the same two baseline origins per pair, the site median
rose from 22,793 to 125,393 requests/s (5.50×). Median p99 fell from 2,248 to
453 µs. These runs used 2,500 measured requests per connection and 200 warmups.
Every pair favored the candidate. This experiment isolates a promising change
for this host and workload. The patch has not been applied to the library or
validated for URL compatibility. Keep it separate from the eight-round table.

## Scope

- PACE commit `4e1653e82be7cf5743bda26916ad67d9c8da9e0d`, release, kqueue,
  [pace_http_gateway](../../http_gateway.cpp) with a [site mode](site.patch) added to the harness only.
  Rust release build with [locked dependencies](Cargo.lock) and the Pingora proxy feature.
  These results cover the two specific programs, with no configuration-file server in the path.
- Apple M6, macOS 27.2.1, loopback, no CPU pinning. Each proxy has one serving
  worker, two round-robin single-worker PACE origins, persistent connections,
  no response cache, no TLS and no access log. Both configure 256 idle slots
  with different pool scopes. The application paths differ in header handling
  and buffering. Proxy CPU, connection reuse rates and memory were not measured.
- Each run starts fresh processes. The runner rotates all four cases, then repeats
  the rotations in reverse order. The control omits the proxy and uses one origin.
  It gives context for host limits and cannot isolate proxy overhead by subtraction.
- [Load generator](../../http_load.cpp) with a [poll patch](poll.patch) for macOS.
  HTTP/1.1 GET /data.bin, 32 connections, one outstanding request each, 200 warmups
  then 5,000 measured requests per connection. Each response must have status 200,
  Content-Length 4096 and exactly 4096 bytes of `x`. Latency includes client scheduling
  and validation. The closed-loop clients offer different request rates to the proxies.
- Runs were short, sharing the machine with the load generator. Keep these figures
  separate from [the older Linux nginx runs](../../../docs/performance/http-gateway.md).
  Multi-worker scaling, TLS and fixed-rate tail latency need separate measurements.

## Reproduce

From the repository root on macOS, with the measured commit available locally, run
the following in a fresh temporary directory. Use an absolute path to the gateway
when calling the runner. Add `--smoke` for a short validation run without writing results.

```sh
work=$(mktemp -d)
cp -R benchmarks/results/pingora-macos-2026-12-18/. "$work/"
mkdir "$work/pace"
git archive 4e1653e82be7cf5743bda26916ad67d9c8da9e0d | tar -xf - -C "$work/pace"
cd "$work"
patch -p1 < site.patch
(cd pace && xmake f -m release --protocol_benchmarks=y --tests=n --examples=n && xmake build pace_http_gateway)
patch -o http_load.cpp pace/benchmarks/http_load.cpp < poll.patch
clang++ -O3 -std=c++20 http_load.cpp -o load
cargo build --release --locked
cp pace/build/macosx/arm64/release/pace_http_gateway baseline
python3 run.py "$work/baseline"

# Optional paired experiment in the temporary tree
patch -p1 < hostname.patch
(cd pace && xmake build pace_http_gateway)
cp pace/build/macosx/arm64/release/pace_http_gateway candidate
python3 compare.py ./baseline ./candidate
```

The runner saves a new `run.json`. The optional [paired runner](compare.py)
writes `paired.json` in the temporary directory. The earlier [six-round pilot](pilot.json)
used the original gateway without the site patch and the [pilot runner change](pilot.patch)
applied to `run.py`. It is excluded from the table.

## Follow-up with the library change and paced

The library change keeps the previous invalid-host error and avoids reparsing normalized
IPv6 site names. [Four pairs against the original baseline](fixed.json) measured 22,696
versus 123,994 requests/s (5.46×), with median p99 of 2,238 versus 537 µs. This uses
the same workload as the diagnostic pairs. The new `pace_gateway_components authority 1 1000000`
mode measures name parsing separately without sockets.

[Six further pairs](standalone.json) compared the fixed C++ site harness (129,461 requests/s,
421 µs p99) with the minimal [paced executable](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md) using TOML
(131,650 requests/s, 408 µs p99). The ranges overlap. The [runner](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/pingora-macos-2026-12-18/standalone.py) keeps
both origins for each pair, reverses order on alternate pairs and measures 5,000 requests
per connection. The two programs use their own pool defaults, both sufficient for 32
clients. These follow-ups did not run Pingora.

To repeat the follow-ups, use the [archived scripts](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/results/pingora-macos-2026-12-18/README.md)
with a checkout that includes `paced`. Use the original `baseline` and `load` from the reproduction
above. In another copy of the updated source, apply `site.patch` to
`benchmarks/http_gateway.cpp` only, build with `--protocol_benchmarks=y --paced=y`
and default protocol features, then copy the resulting `pace_http_gateway` and `paced`
into the temporary benchmark directory as `fixed` and `paced`. Run the following there.

```sh
python3 compare.py ./baseline ./fixed
python3 standalone.py ./fixed ./paced
```

The scripts write `paired.json` and `standalone.json` in that directory.
