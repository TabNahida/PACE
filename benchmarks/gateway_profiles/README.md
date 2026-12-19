# Reproducing the 1.3.0 gateway measurements

Use a clean Linux checkout with CPUs 0–11 available, an unprivileged account, a file descriptor
limit of at least 8192, `/proc`, `taskset`, nginx with HTTP/2 and TLS, xmake, C++20, Cargo, Python
3.10 or later and Go. The scripts launch temporary loopback servers on ephemeral ports. Keep unrelated
work off the machine. The two experiments use different load generators and run separately.

## HTTP/1.1 forwarding

From the repository root, set `bin` to the xmake output for this machine. Build the plain Pingora
peer in its default target directory. Only the feature experiment below needs its TLS feature.

```sh
set -e
bin=build/linux/x86_64/release
xmake f -c -m release --paced=y --http1=y --tests=n --examples=n --uring=y \
  --protocol_benchmarks=y --tls=n --websocket=n --dns=n -y
for target in pace_http_gateway pace_http_load paced
do
    xmake build -y "$target"
done
cargo build --manifest-path benchmarks/pingora/Cargo.toml --release --locked
```

For a quick local comparison, run one Host workload with four workers, 32 connections and
4 KiB responses. Each front end runs three times for five seconds. Allow about a minute plus
startup and warmup. Use a fresh output directory for each new comparison. The runner resumes
an interrupted run in the same directory. Inspect `quick.json` directly. Short samples are
excluded from both longer reports.

```sh
sh benchmarks/run_paced_matrix.sh "$bin" build/gateway-quick --quick
```

For the four-workload report, use the default scope instead.

```sh
sh benchmarks/run_paced_matrix.sh "$bin" build/gateway-trials
python3 scripts/report_paced_matrix.py --focused --import-dir build/gateway-trials \
  --output build/gateway-report --html build/gateway-report/focused.html
python3 scripts/report_paced_matrix.py --focused --check --output build/gateway-report \
  --html build/gateway-report/focused.html
```

The default run takes about 42 minutes. It compares `paced` on epoll and io_uring with nginx
and Pingora. From a base of four workers, 32 connections and 4 KiB, change one variable at a
time to one worker, 256 connections or 64 KiB. Four workloads × four front ends × five rotations
give 80 measurements of 30 seconds each. Six short runs check headroom. To inspect the archived
results without running any servers, use [the report checks](../results/paced-1.3.0-linux/README.md).

The front end uses CPU 0 or CPUs 0–3. Two independent PACE HTTP/1.1 origins use epoll on 4–5
and 6–7. Each of four independent Linux epoll clients uses one CPU from 8–11. The runner checks worker
backends or process descriptors, checks the requested path and Host selection, validates status,
length and every payload byte, and reconciles the number of requests at the origins. Each client
waits at a barrier before steady state and at another before teardown. All connections make
200 warmup requests each. Closed-loop trials keep one outstanding request per connection.
Scheduled trials charge the delay from the planned arrival, including time waiting for a free
connection. The clients drain the final responses and wait for the full interval.

## Extended controls

Only request the full sweep to investigate routing, buffering or tail latency. It takes at least
5 hours 40 minutes plus startup, warmup and any flagged repeats. Use a separate directory.

```sh
sh benchmarks/run_paced_matrix.sh "$bin" build/gateway-full --full
python3 scripts/report_paced_matrix.py --import-dir build/gateway-full --repeat-bin "$bin" \
  --output build/gateway-report --html build/gateway-report/matrix.html
python3 scripts/report_paced_matrix.py --check --output build/gateway-report \
  --html build/gateway-report/matrix.html
```

- `proxy_site` compares `paced`, an equivalent hand-written `http::app`, nginx and a two-origin
  [Pingora service](../pingora/src/main.rs). The positive request uses `Host: localhost` and
  `/data.bin`. Each implementation must reject an unmatched host before the measurement.
- `proxy_fixed` uses `http1::app`, nginx's default server and Pingora with the Host filter
  disabled. It measures fixed routing and contains no `paced` process.
- The two nginx buffering settings run as a separate paired control for 64 KiB responses.
  All primary rows use `proxy_buffering on` and `proxy_max_temp_file_size 0`.
- Compare the two PACE entry points within the same protocol, worker count and backend.
  The report runs six alternating pairs when median throughput drops by more than 5% or
  median p99 rises by more than 10%. The independent repeats stay out of the initial medians.

The runner resumes only matching trials in the same order. Reuse the commands after interruption.
Keep source, builds, machine and output directory unchanged until all rechecks finish.
The report keeps per-trial records and common metadata in `trials.json.gz` or `focused.json.gz`. Pass `--html PATH`
to generate an offline comparison with adjustable routing, worker count, connections and payload.
Without `--import-dir` the renderer reads the existing archive.

## Feature profiles

Use a separate clean build for these profiles. This also gives Pingora a separate target directory.
The HTTP clients and origins are in [traffic.go](traffic.go) and use only Go's standard library.

```sh
set -e
bin=build/profiles/linux/arm64/release
xmake f -c -m release -o build/profiles --tests=n --examples=n --paced=y --uring=y \
  --tls=y --crypto=openssl --http2=y --http3=y --dns=y -y
xmake build -y paced
cargo build --manifest-path benchmarks/pingora/Cargo.toml --release --locked \
  --features tls --target-dir build/pingora-tls
CGO_ENABLED=0 go build -trimpath -o build/traffic benchmarks/gateway_profiles/traffic.go
python3 scripts/run_paced_profiles.py --paced "$bin/paced" --traffic build/traffic \
  --pingora build/pingora-tls/release/pingora-peer --seconds 20 --workers 4 \
  --repeats 3 --resume --output build/gateway-profiles.json
python3 scripts/report_paced_profiles.py --source build/gateway-profiles.json --output build/gateway-report
python3 scripts/report_paced_profiles.py --check --output build/gateway-report
```

These supplementary trials default to four workers and three 20 s rotations. The report also accepts
`--seconds 30 --workers 1 4 --repeats 5` for extended measurements in another directory.
For a loopback functional check, use `--local --seconds 1 --repeats 1` with a separate output
file. That mode runs only `paced`, drops CPU pinning and shortens the idle profile. It cannot
produce a publishable report.

| Profile | Connections | Scheduled requests/s | Work per request |
|:--|--:|--:|:--|
| `plain` | 32 | 4,000 | Host match and proxy a 4 KiB HTTP/1.1 response |
| `tls` | 32 | 4,000 | Same path over TLS 1.3 with HTTP/1.1 |
| `h2` | 4 | 4,000 | TLS 1.3 and HTTP/2, eight concurrent streams per connection |
| `upload` | 32 | 320 | POST 256 KiB and verify the upload at the origin |
| `slow` | 32 | 64 | Receive 512 KiB in 16 KiB reads with 10 ms between reads |
| `persistent` | 512 | 51.2 | One GET per connection every 10 seconds |
| `static` | 32 | 4,000 | Read the same 4 KiB local file |
| `static_cached` | 32 | 4,000 | PACE in-memory file contents or nginx open file cache |
| `proxy_cached` | 32 | 4,000 | PACE memory cache or nginx file-backed proxy cache |

Warmup opens the connections and issues one request per stream before counters start. A new
downstream connection during measurement fails the trial. The client checks the negotiated
protocol, verifies TLS using the repository's localhost test CA, and checks every byte of every
response. It never skips a late arrival. Service time begins just before the request, while
scheduled time also includes dispatch delay. The origin counts each connection on its first
data request, excluding readiness probes. After warmup the proxy hit ratio is
`1 - forwarded / completed`. A static file has no upstream hit ratio.

The fixed-rate table measures cost and latency at a specified load. The TLS rows exclude
connection setup and certificate exchange. The slow-reader delay is part of the reported service
time. The two file-cache implementations cache different objects. The minimal Pingora proxy has
no static or response-cache implementation and appears only in forwarding profiles.

### Checking a change to the HTTP/2 server

The recorded experiments first ran all nine workloads with the HTTP/2 reader and writer from
`feebcd0d`. The server change in `938ae31f` enables `TCP_NODELAY` for both plain TCP and TLS
over TCP. To reproduce this comparison use separate build directories for the two revisions.
Keep the original Go client, nginx, Pingora and measurement scripts. After the initial report,
supply the path to the newly built server in `new_paced` and repeat only the affected workload.

```sh
python3 scripts/run_paced_profiles.py --paced "$new_paced" --traffic build/traffic \
  --pingora build/pingora-tls/release/pingora-peer --profiles h2 --seconds 20 --workers 4 \
  --repeats 3 --resume --output build/h2-recheck.json
python3 scripts/report_paced_profiles.py --source build/gateway-profiles.json \
  --h2-recheck build/h2-recheck.json --output build/gateway-report
python3 scripts/report_paced_profiles.py --check --output build/gateway-report
```

The reporter checks the runner, build features, client and reference proxy hashes and allows
only the server executable hash and selected profile list to change. Each row retains the
original median beside the new median. A fresh benchmark with the current code only needs
the regular commands above.

## Isolating the HTTP/1 fixed-length read change

To reproduce the [paired comparison](compare_forwarding.py), first build the HTTP/1.1 binaries
as above. Build another copy with the same configuration and the pre-change `src/http1/http1.cpp`
from `168202bd`. Leave the other sources unchanged. Pass the old `paced` as `before`.
The runner always uses the new `pace_http_gateway` origins and `pace_http_load` clients.
Within each cell only the front end changes. Each executable runs six times for 30 seconds each,
three times first and three times second. A repeat with the same command resumes after the last
verified trial. Use `--preview` in a separate output directory for two short pairs.

```sh
bin=build/linux/x86_64/release
python3 benchmarks/gateway_profiles/compare_forwarding.py --bin "$bin" --baseline "$before" \
  --focused --output build/gateway-report
python3 benchmarks/gateway_profiles/compare_forwarding.py --focused --output build/gateway-report --check
```

The focused comparison tests the split response path with 64 KiB, four workers and 32 connections.
It takes about 12 minutes for the two I/O backends together.
