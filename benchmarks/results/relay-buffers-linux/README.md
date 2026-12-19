# Relay copy buffers on Linux ARM64

For [#69](https://github.com/TabNahida/PACE/issues/69), growing the download buffer from
16 to 64 KiB reduced approximately 66 logical writes per MiB to 16–20. The two active
buffers together peaked at 80 KiB per download, up from 32 KiB. TCP throughput rose
15–45% in these runs. TLS gains ranged from 0.4% to 68% and depended on the backend.
Single-flow QUIC on epoll was highly variable and often slower. Keep the 16 KiB
default. Consider growth on sustained downloads after testing the deployed transport,
concurrency and memory budget.

## Method

Ubuntu 26.10 guest, Linux 7.3.0-9-generic, ARM64, 7 vCPUs, 8 GiB RAM, xmake 3.1.0,
release build with AWS-LC. One PACE I/O context runs the TCP origin, relay and client
on IPv4 loopback. Each flow has its own connections, including one QUIC connection
per QUIC download. The origin writes identical 64 KiB blocks. Only the downstream
transport and download copy policy vary within a concurrency and backend group.
Splice is off. These figures cover the portable copy path in a VM. Production links,
other workloads and multi-worker servers can behave differently.

- `fixed` uses 16,384 bytes in both directions.
- `grow` starts at 16,384 and doubles after full reads up to 65,536 bytes on download.
- `frame` uses 16,377 to 65,529 bytes on download to leave room for a seven-byte
  application header. The probe sends payload only. Upload stays at 16 KiB throughout.

Each cell gets an 8 MiB warm-up followed by five fresh-process measurements with
rotating policy order. Each measurement transfers 128 MiB total, either one download
or eight concurrent 16 MiB downloads. Timing begins when every connection is ready
and ends when the last client has checked the payload. Handshakes and final teardown
are outside this interval. The probe checks EOF and relay counters before exiting.
The runner records successful runs only and stops on failure.

Columns report independent medians except peak memory, which uses the maximum.
Throughput is aggregate payload per wall second. Percentages compare median throughput
against the matching fixed setting. Writes count download-side relay observer calls.
System calls, TLS records and QUIC packets can have different counts. CPU covers the
whole process including peers and payload verification, with 100% equal to one core.
Peak is the sum of active relay buffer capacities inferred from read spans, with a
16 KiB minimum for each pooled slot. This excludes allocator overhead, idle pool
slots (up to 16 × 16 KiB per context), protocol and socket buffers, and other RSS.

## epoll

[90 measurements](epoll-relay.csv)

| Transport | Flows | Policy | MiB/s | vs fixed | Writes/MiB | CPU % | CPU ms/MiB | Peak KiB |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| TCP | 1 | fixed | 4210.3 | — | 66.06 | 99.7 | 0.237 | 32.000 |
| TCP | 1 | grow | 4840.5 | +15.0% | 16.53 | 99.7 | 0.206 | 80.000 |
| TCP | 1 | frame | 4817.4 | +14.4% | 16.53 | 99.7 | 0.207 | 79.993 |
| TCP | 8 | fixed | 3519.1 | — | 66.06 | 99.7 | 0.283 | 256.000 |
| TCP | 8 | grow | 4131.9 | +17.4% | 16.62 | 99.7 | 0.241 | 640.000 |
| TCP | 8 | frame | 3986.7 | +13.3% | 17.12 | 99.7 | 0.250 | 639.945 |
| TLS | 1 | fixed | 1111.5 | — | 66.06 | 63.2 | 0.572 | 32.000 |
| TLS | 1 | grow | 1867.3 | +68.0% | 16.53 | 99.7 | 0.534 | 80.000 |
| TLS | 1 | frame | 1828.4 | +64.5% | 16.53 | 99.7 | 0.545 | 79.993 |
| TLS | 8 | fixed | 1057.2 | — | 66.06 | 64.0 | 0.601 | 256.000 |
| TLS | 8 | grow | 1756.2 | +66.1% | 16.76 | 99.7 | 0.568 | 640.000 |
| TLS | 8 | frame | 1598.9 | +51.2% | 16.76 | 99.7 | 0.572 | 639.945 |
| QUIC | 1 | fixed | 1399.9 | — | 66.06 | 95.7 | 0.684 | 32.000 |
| QUIC | 1 | grow | 962.0 | -31.3% | 18.68 | 69.2 | 0.707 | 80.000 |
| QUIC | 1 | frame | 857.0 | -38.8% | 16.53 | 54.8 | 0.650 | 79.993 |
| QUIC | 8 | fixed | 1285.8 | — | 66.06 | 95.8 | 0.745 | 256.000 |
| QUIC | 8 | grow | 1352.2 | +5.2% | 16.62 | 95.9 | 0.709 | 640.000 |
| QUIC | 8 | frame | 1321.3 | +2.8% | 16.88 | 96.2 | 0.714 | 639.945 |

## io_uring

[90 measurements](io_uring-relay.csv)

| Transport | Flows | Policy | MiB/s | vs fixed | Writes/MiB | CPU % | CPU ms/MiB | Peak KiB |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| TCP | 1 | fixed | 3073.3 | — | 66.06 | 99.7 | 0.324 | 32.000 |
| TCP | 1 | grow | 4284.8 | +39.4% | 17.59 | 99.7 | 0.233 | 80.000 |
| TCP | 1 | frame | 4226.0 | +37.5% | 17.45 | 99.7 | 0.236 | 79.993 |
| TCP | 8 | fixed | 2911.4 | — | 66.06 | 99.7 | 0.342 | 256.000 |
| TCP | 8 | grow | 4217.7 | +44.9% | 16.96 | 99.7 | 0.236 | 640.000 |
| TCP | 8 | frame | 4182.4 | +43.7% | 16.98 | 99.7 | 0.238 | 639.945 |
| TLS | 1 | fixed | 1022.4 | — | 66.06 | 65.2 | 0.621 | 32.000 |
| TLS | 1 | grow | 1089.9 | +6.6% | 17.52 | 62.5 | 0.574 | 80.000 |
| TLS | 1 | frame | 1076.4 | +5.3% | 17.52 | 64.6 | 0.597 | 79.993 |
| TLS | 8 | fixed | 1021.5 | — | 66.06 | 66.6 | 0.650 | 256.000 |
| TLS | 8 | grow | 1025.5 | +0.4% | 16.79 | 61.3 | 0.595 | 640.000 |
| TLS | 8 | frame | 1071.0 | +4.8% | 16.62 | 64.2 | 0.592 | 639.945 |
| QUIC | 1 | fixed | 1144.2 | — | 66.06 | 99.7 | 0.864 | 32.000 |
| QUIC | 1 | grow | 1462.0 | +27.8% | 19.62 | 97.2 | 0.667 | 80.000 |
| QUIC | 1 | frame | 1455.9 | +27.2% | 19.62 | 97.3 | 0.671 | 79.993 |
| QUIC | 8 | fixed | 1113.4 | — | 66.06 | 99.7 | 0.896 | 256.000 |
| QUIC | 8 | grow | 1421.6 | +27.7% | 18.84 | 99.7 | 0.701 | 640.000 |
| QUIC | 8 | frame | 1400.5 | +25.8% | 19.09 | 99.7 | 0.712 | 639.945 |

## Single-flow QUIC follow-up on epoll

The initial 31.3% drop for `grow` did not repeat consistently. In nine more rounds
at 128 MiB it was 1.6% ahead. Increasing the transfer to 1 GiB gave a 12.6% drop.
In the longer runs both growth policies consumed less CPU per MiB but also used less
CPU per wall second. Fewer writes alone do not predict elapsed time. These counters
cannot isolate the source of the waits. The follow-ups are reported separately.

[128 MiB, nine rounds](epoll-quic-recheck.csv)

| Transport | Flows | Policy | MiB/s | vs fixed | Writes/MiB | CPU % | CPU ms/MiB | Peak KiB |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| QUIC | 1 | fixed | 1402.8 | — | 66.06 | 95.9 | 0.685 | 32.000 |
| QUIC | 1 | grow | 1425.4 | +1.6% | 18.02 | 93.0 | 0.642 | 80.000 |
| QUIC | 1 | frame | 1092.4 | -22.1% | 18.62 | 72.9 | 0.661 | 79.993 |

[1 GiB, nine rounds](epoll-quic-long.csv)

| Transport | Flows | Policy | MiB/s | vs fixed | Writes/MiB | CPU % | CPU ms/MiB | Peak KiB |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| QUIC | 1 | fixed | 1478.6 | — | 66.06 | 99.5 | 0.672 | 32.000 |
| QUIC | 1 | grow | 1291.8 | -12.6% | 16.25 | 80.2 | 0.629 | 80.000 |
| QUIC | 1 | frame | 1011.8 | -31.6% | 16.52 | 64.8 | 0.625 | 79.993 |

## Reproduce

Run the [driver](../../relay_buffers.py) and [probe](../../relay_buffers.cpp) from
the repository root so that the test certificates can be loaded.

```sh
xmake f -c -m release --proxy=y --tests=y --examples=n --uring=y --tls=y --crypto=aws-lc --http2=y --quic=y --dns=y --protocol_benchmarks=y -y
xmake build -y pace_relay_buffers
probe=build/linux/arm64/release/pace_relay_buffers
PACE_IO_BACKEND=epoll python3 benchmarks/relay_buffers.py "$probe" > epoll-relay.csv
PACE_IO_BACKEND=io_uring python3 benchmarks/relay_buffers.py "$probe" > io_uring-relay.csv
PACE_IO_BACKEND=epoll python3 benchmarks/relay_buffers.py "$probe" --transport quic --streams 1 --rounds 9 > epoll-quic-recheck.csv
PACE_IO_BACKEND=epoll python3 benchmarks/relay_buffers.py "$probe" --transport quic --streams 1 --rounds 9 --total-mib 1024 > epoll-quic-long.csv
```
