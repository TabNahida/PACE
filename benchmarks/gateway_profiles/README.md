# HTTP gateway measurements on Linux

Use the `http::app` benchmark to compare a virtual host and two upstreams on epoll and
io_uring with nginx and a Pingora proxy. For the earlier TOML server see the archive below.

## HTTP/1.1 forwarding

Run from the repository root on a Linux host with CPUs 0–11 available, `/proc`, `taskset`,
an unprivileged account, a file descriptor limit of at least 8192, xmake, C++20, Cargo,
Python 3.10 or later and nginx at `/usr/sbin/nginx`. Allow io_uring on the test host.
Set `bin` to match your xmake platform and architecture.

```sh
set -e
bin=build/linux/x86_64/release
xmake f -c -m release --http1=y --tests=n --examples=n --uring=y \
  --protocol_benchmarks=y --tls=n --websocket=n --dns=n -y
xmake build -y pace_http_gateway pace_http_load
cargo build --manifest-path benchmarks/pingora/Cargo.toml --release --locked
sh benchmarks/run_gateway_matrix.sh "$bin" build/gateway-quick --quick
```

The quick check uses four workers, 32 connections and 4 KiB responses. It measures each
frontend three times for five seconds. Inspect `build/gateway-quick/quick.json`. The
[runner](../../scripts/run_gateway_benchmarks.py) starts temporary loopback processes,
checks Host handling and worker backends and records the binary hashes and individual
trials. Use a new output directory for each comparison. Repeating the same command resumes
an interrupted run if the workload and build match.

## Extended controls

Choose one of these longer runs. The default focused run varies one factor at a time from
the quick workload, using one worker, 256 connections or a 64 KiB response. The full run
also covers 64-byte responses, fixed upstream routing, nginx buffering and controlled
arrival rates. It runs all combinations of payload size, connection count and worker
count for both routing modes.

```sh
sh benchmarks/run_gateway_matrix.sh "$bin" build/gateway-focused
sh benchmarks/run_gateway_matrix.sh "$bin" build/gateway-full --full
```

Both modes reserve CPUs 0–3 for the frontend, 4–7 for two origins and 8–11 for four
clients. Inspect the short `headroom4-*.json` controls for client or origin saturation
before interpreting the five 30-second trials per case. Compare throughput alongside
p99, CPU time per request, upstream reuse and errors. Keep `proxy_site` and `proxy_fixed`
results separate. The latter skips virtual-host selection.

## Archived paced results

The [PACE 1.3.0 report](../results/paced-1.3.0-linux/README.md) includes the earlier
`paced` executable and feature profiles. Its [original run instructions](https://github.com/TabNahida/PACE/blob/v1.4.1/benchmarks/gateway_profiles/README.md)
require a checkout with that executable and the matching scripts. PACE 1.5.0 keeps the
raw results and offline checks. The current gateway matrix has a different set of
frontends and writes its own JSON.

To verify the archived tables or produce a local HTML comparison without starting servers,
run the following from the repository root.

```sh
python3 scripts/report_paced_matrix.py --focused --check
python3 benchmarks/gateway_profiles/compare_forwarding.py --focused --check --output benchmarks/results/paced-1.3.0-linux
python3 scripts/report_paced_matrix.py --check
python3 scripts/report_paced_profiles.py --check
python3 scripts/report_paced_matrix.py --focused --html build/reports/paced-1.3.0.html
```
