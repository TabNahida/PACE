# CPU hot paths, December 2026

[简体中文](README.zh.md) · [Mac raw trials](raw/macos-openssl/summary.csv) · [AWS-LC Mac raw trials](raw/macos-aws/summary.csv)

The comparison starts from `ddb6d58fa5069424f6ea56ec0acdabbd281d2f00`. The Apple arm64 host runs
macOS 27.2.1 with Apple Clang 21.0.0. The Linux performance host is a Debian 13 KVM guest with
16 vCPUs on a Xeon E5-2683 v4 and GCC 14.2.0. Both use release builds. The Linux comparison targets
SSE4.2 and pins the microbenchmarks to one vCPU. The macOS build selects NEON. Each microbenchmark
warms up before timing, verifies its output and reports its average time per operation.
Paired trials alternate execution order and the tables use the median. The trial files retain
individual rates, elapsed times per operation, checksums and binary hashes.

## macOS arm64

| Probe | Workload | Parent | Candidate | Change |
|:--|:--|--:|--:|--:|
| Task spawn and completion, OpenSSL build | 100,000 tasks | 18.17 ns | 11.70 ns | −35.6% |
| HTTP/1 fields, AWS-LC build | 2 fields | 41.61 ns | 41.14 ns | −1.1% |
| HTTP/1 fields, AWS-LC build | 8 fields | 249.06 ns | 195.23 ns | −21.6% |
| HTTP/1 fields, AWS-LC build | 64 fields | 2,718.27 ns | 2,132.22 ns | −21.6% |
| HPACK and QPACK Huffman, AWS-LC build | Decode 97 bytes | 214.67 ns | 137.38 ns | −36.0% |
| HPACK and QPACK Huffman, AWS-LC build | Count 97 bytes | 185.35 ns | 99.31 ns | −46.4% |
| QUIC AES-128-GCM, AWS-LC | Seal and open one datagram | 363.90 ns | 327.20 ns | −10.1% |
| QUIC AES-128-GCM, AWS-LC | Seal and open three datagrams | 718.99 ns | 632.40 ns | −12.0% |

The provider labels on non-crypto rows identify the build. The parser and allocator use the same code
with either provider. The initial OpenSSL screening saw a 12.9% reduction at 8 HTTP/1 fields,
19.6% at 64 fields, 35.4% for the 97-byte Huffman decode and 6.5% for one QUIC datagram.
The OpenSSL repeat varied substantially across trials. Its median reduction was 18.0% at 8 fields.
The 64-field and 97-byte decode medians were within 1.3% of their parent values.
[OpenSSL screening](raw/macos-screening) · [OpenSSL repeat](raw/macos-openssl/summary.csv)

The OpenSSL component suite recorded a cost of 14.52 to 16.11 ns for unstarted tasks and 65.90 to
73.85 ns for await chains outside a context. The short standalone await chains inside a running
OpenSSL context were within 2% in a 12-pair rerun. The AWS-LC build showed a larger gain for those
await chains. The spawn benchmark provides direct evidence for the frame pool on the reactor path.
[Parent components](raw/macos-parent-suites/components.md) · [Candidate components](raw/macos-candidate-suites/components.md) · [Focused rerun](raw/macos-frames/summary.csv)

## Linux x86_64

| Probe | Provider | Parent | Candidate | Change |
|:--|:--|--:|--:|--:|
| In-context await chain, depth 4 | OpenSSL | 161.91 ns | 124.51 ns | −23.1% |
| HTTP/1 SSE4.2, 2 fields | OpenSSL | 127.20 ns | 133.32 ns | +4.8% |
| HTTP/1 SSE4.2, 8 fields | OpenSSL | 673.94 ns | 646.85 ns | −4.0% |
| HTTP/1 SSE4.2, 64 fields | OpenSSL | 8,473.43 ns | 7,530.61 ns | −11.1% |
| Decode a 97-byte Huffman string | OpenSSL | 408.82 ns | 349.71 ns | −14.5% |
| Decode a 97-byte Huffman string | AWS-LC | 410.13 ns | 349.36 ns | −14.8% |
| QUIC AES-128-GCM seal/open per datagram | OpenSSL | 1,730.24 ns | 1,670.66 ns | −3.4% |
| QUIC AES-128-GCM seal/open per datagram | AWS-LC | 1,330.09 ns | 1,163.91 ns | −12.5% |
| QUIC bulk goodput | OpenSSL | 62.64 MiB/s | 67.94 MiB/s | +8.5% |

The SSE4.2 follow-up used seven pairs after raising the vector line scan cutoff to 32 bytes.
The two-field field-scan case remained 4.8% slower. The eight- and 64-field cases improved.
[Final SSE4.2 trials](raw/linux-sse-tuned/summary.csv)

The QUIC 64-byte median round trip was 45.98 µs on the parent and 47.10 µs on the candidate,
with overlapping ranges across the three trials. OpenSSL X25519 resumed handshakes gained
2.9–3.0% and the hybrid cases gained 0.2–1.8%. AWS-LC Linux resumed rates ranged from
−0.6% to +1.6%. Bulk TLS medians on Linux were within 1.2% of the parent.
[Linux OpenSSL trials](raw/linux-openssl/summary.csv) · [Linux AWS-LC trials](raw/linux-aws/summary.csv)

## TLS handshake and bulk

The handshake probe verifies 200 sequential loopback connections per case, including peer
authentication and the expected resumption state. The bulk probe transfers 32 MiB in 16 KiB writes
after the handshake. The older program uses libssl at `86b4a7a` with the same OpenSSL 3.5.7 package.
[Historical probe and fixture method](../tcp-tls-2026-12-02/README.md)

| macOS OpenSSL screening, resumed handshakes/s | Parent | Candidate | libssl | Candidate vs libssl |
|:--|--:|--:|--:|--:|
| ECDSA P-256 / X25519 | 5,531 | 5,755 | 5,699 | +1.0% |
| ECDSA P-256 / X25519MLKEM768 | 4,383 | 4,489 | 4,490 | −0.02% |
| RSA 2048 / X25519 | 5,554 | 5,738 | 5,737 | +0.02% |
| RSA 2048 / X25519MLKEM768 | 4,363 | 4,479 | 4,639 | −3.4% |

The screening medians improved 2.4–4.0% from the parent. Repeat medians varied from −1.7% to +3.2%
against the parent. The repeat had wide min–max ranges for both engines, so the remaining gap is
inconclusive in that repeat. The final five TLS trials on macOS measured a 0.9–3.2% gap to libssl,
with parent-relative changes of −2.7% to +0.8%. AWS-LC resumed rates rose 1.3–4.1%. Bulk and per-record seal/open rates are in the raw
trials. The parent already reused a keyed AEAD context and allocated one buffer per TLS record.
The change to TLS is in the key schedule. A TLS 1.3 label fits in stack storage and the one-block
HKDF case uses one HMAC through the selected provider.
[OpenSSL screening](raw/macos-screening) · [OpenSSL repeat](raw/macos-openssl/summary.csv) · [AWS-LC repeat](raw/macos-aws/summary.csv) · [Final OpenSSL trials](raw/macos-openssl-final/summary.csv)

QUIC receive keeps the header and ciphertext in one allocation. Encrypting an ordinary transport
packet uses one pre-sized output buffer. Tracing copies the plaintext for qlog and piggybacked ACKs
can have their own frame buffer. The QUIC microbenchmark times independent UDP datagrams, including
a three-datagram flight under the same key.

## TLS receive scratch experiment

A prototype extended the task pool from 4 KiB to 32 KiB while keeping the 128 KiB budget.
That admits the TLS receive coroutine with its 16 KiB ciphertext scratch and can also admit
socket input scratch in larger frames. Five alternating OpenSSL trials compared it with the
small-frame candidate on macOS. AES-GCM bulk medians were 1,402 and 1,522 MiB/s, with
overlapping trial ranges. ChaCha20-Poly1305 fell from 775 to 731 MiB/s. Resumed handshake
medians also fell. The shipped pool keeps the 4 KiB size limit.

Reproduce by changing only `largest_frame` in `src/runtime/io_context.cpp` to 32768 and
rebuilding `pace_tls_bench`; run the two binaries in alternating order with the same fixtures.
[Scratch experiment trials](raw/macos-large-frame)

## Header storage experiment

The four-inline-field prototype was discarded. The standalone probe runs the parent's HTTP/1 field
parser on the same two-, eight- and 64-field inputs. It counts allocations for one parse separately
from the elapsed-time trials.

| Fields | Allocations, parent → prototype | Parent | Prototype |
|--:|:--|--:|--:|
| 2 | 1 → 0 | 42.80 ns | 29.82 ns |
| 8 | 3 → 3 | 228.03 ns | 230.58 ns |
| 64 | 59 → 59 | 2,588.99 ns | 2,611.28 ns |

The prototype increases each map from 64 to 240 bytes on macOS arm64. It reduces the allocation
count for the smallest case. The typical case still allocates the backing vector and its longer
field values. Instruments could not create its cache in the Mac sandbox, and the Linux host
had no `perf` executable.
[Allocation counter and timing probe](header-storage/probe.cpp) · [Prototype patch](header-storage/four-inline-fields.patch)

## HTTP/1 buffered head copy

A second allocation counter tested the parent's HTTP/1 receive pattern against parsing the
same bytes through a view. The ordinary allocation count fell from 2, 4 and 60 to 1, 3 and 59
for the two-, eight- and 64-field inputs. The five-pair macOS medians went from 61.67 to
44.59 ns, 263.27 to 243.56 ns and 2,858.78 to 2,762.45 ns. This isolates the head copy and
field parsing from socket I/O. The candidate keeps the owning request and response fields
and consumes the receive buffer after parsing them.

Apply [the probe patch](head-copy/borrowed-head-probe.patch) to a copy of the header storage
probe, then build it against the parent headers. Run with the argument `copy` for the
parent pattern and with no argument for borrowing. [Raw trials](head-copy)

## CPU work stealing

Four workers process 4,096 SHA-256 jobs for 4 KiB and 64 KiB request bodies. A quarter of the jobs
use the larger body in both cases. The balanced workload mixes large jobs into each partition.
The skewed workload assigns all large jobs to one partition. Workers claim batches of eight jobs.
The checksum agrees for static assignment and stealing. Each trial times completion of the entire
batch, with thread creation outside the timed interval.

| macOS, OpenSSL, median of six trials | Static | Steal |
|:--|--:|--:|
| Even distribution | 9.30 ms | 8.54 ms |
| Skewed distribution | 21.53 ms | 8.50 ms |

| Linux, AWS-LC, median of six trials | Static | Steal |
|:--|--:|--:|
| Even distribution | 68.45 ms | 68.44 ms |
| Skewed distribution | 203.96 ms | 68.25 ms |

An offload design could transfer only a CPU function with owned input and post its result back to
its original context. That would leave the coroutine, socket, deadlines and cancellation state on
that context. This prototype measures hashing batches and the effect of skew. An end-to-end
comparison would also need transfer, cancellation and reactor wake-up costs on a live server.
The runtime scheduling policy stays unchanged.
[Prototype](../../cpu_stealing.cpp) · [Mac trials](raw/stealing-macos.csv) · [Linux trials](raw/stealing-linux.csv)

## Existing suites

The baseline runner measures runtime hot paths, networking hot paths, components, routing,
gateway components, HTTP close, protocol multiplexing, WebSocket and QUIC transport.
The checked-in QUIC transport probe is Linux-only. All timed suites completed on both hosts with OpenSSL.
[macOS parent suites](raw/macos-parent-suites/README.md) · [macOS candidate suites](raw/macos-candidate-suites/README.md)

[Linux parent suites](raw/linux-parent-suites/README.md) · [Linux candidate suites](raw/linux-candidate-suites/README.md)

## Verification

The full macOS all-protocol builds passed 67 OpenSSL cases and 66 AWS-LC cases with corpus
replay. ASan/UBSan component tests covered runtime, HTTP/1, HTTP/2, HTTP/3, TLS and QUIC.
The HTTP/1 request and response, HPACK, QPACK, TLS record and QUIC wire fuzz targets ran
individually. The Huffman decoder matched the parent in 755,360 differential comparisons.
MinGW i386 and x86_64 cross-builds used `libssl_test_peers=n`.

On Linux, the OpenSSL all-protocol test run passed 17 of 24 suites. The failing cases in
direct client, HTTP/1, gateway, native TLS, network, proxy and unified client reproduced
with the same case counts on the parent. The SSE4.2/scalar differential case passed
24,721 assertions on the candidate.

## Reproduce

Build the candidate and an archive of its parent with the same provider and compiler flags.
On the parent, apply the adapter that gives the existing HTTP/1 field parser linkage for the
probe. Copy `xmake/benchmarks.lua`, `benchmarks/cpu_hotpaths.cpp` and
`benchmarks/cpu_stealing.cpp` to the archive. The adapter leaves the parser algorithm as it was.

```sh
mkdir -p build/cpu-parent
git archive ddb6d58 | tar -xf - -C build/cpu-parent
(
    cd build/cpu-parent
    patch -p1 < ../../benchmarks/results/cpu-paths-2026-12/parent-http1-probe.patch
)
xmake f -P . -m release -o build/cpu --crypto=openssl --tls=y --dns=y --http2=y --http3=y \
    --quic=y --proxy=y --components=y --scaling=y --protocol_benchmarks=y -y
xmake -P .
```

Use `--crypto=aws-lc` for the other provider. On the
Linux host use `nas.sh build` and add `--uring=y --cxflags=-msse4.2` to both configurations.
Set `parent_bin` and `candidate_bin` to the directories containing the executables.
Use `nas.sh bench` for each Linux measurement. The optional TLS inputs follow the
[fixture method](../tcp-tls-2026-12-02/README.md).

```sh
python3 scripts/run_cpu_hotpaths.py --parent "$parent_bin" --candidate "$candidate_bin" \
    --provider openssl --revision ddb6d58fa5069424f6ea56ec0acdabbd281d2f00 \
    --certs "$fixtures" --tls-delay 3 --output build/cpu-paired
"$candidate_bin/pace_cpu_stealing" > build/cpu-stealing.csv
python3 scripts/run_baseline.py --source . --build-dir build/cpu --output build/cpu-suites \
    --label 'CPU candidate' --repeats 3 \
    --suites runtime_hotpaths,net_hotpaths,components,router,gateway_components,http_close,protocol_multiplex,websocket,quic_transport
```

For the header storage experiment, compile `header-storage/probe.cpp` with
`clang++ -std=c++20 -O3 -DNDEBUG -Iinclude`. Repeat with the patched header in an include
directory ahead of `include`. Run eight alternating pairs. The probe counts ordinary C++
allocations; provider and C allocator internals are outside that count.
