# Continuous integration and architecture coverage

[简体中文](ci.zh.md) · [Contributing](README.md)

PACE's CI separates native execution, emulated execution and compilation against a foreign SDK. A green
compile-only job is not evidence that networking ran on that device. The tables below describe the configured
checks; the [workflow results](https://github.com/TabNahida/PACE/actions) show the exact revision and jobs that
passed. CI checks correctness only: it discards benchmark timings and publishes no performance rankings.
Published performance measurements come from local Linux.

## Workflows

The workflows live in `.github/workflows/`. The table lists their main triggers. QUIC group controls run on request.

| Workflow | File | Checks |
|---|---|---|
| Build and functional validation | `ci.yml` | Native builds and tests on Linux, macOS, Windows and FreeBSD; sanitizers; each module on its own |
| Architecture portability | `portability.yml` | QEMU execution on four Linux architectures, Android and iOS compilation, MinGW |
| Protocols and modern compilers | `quic-backends.yml` | All protocols on GCC 15, GCC 16 and Clang 21, named modules and QUIC transport tests |
| C++ named modules | `modules.yml` | `import pace` with Clang 18 in three configurations |
| Code style | `style.yml` | clang-format, generated module interfaces, version consistency |
| Static analysis | `tidy.yml` | clang-tidy on every library source and on the lines a change touches |
| Documentation | `docs.yml` | Translations, structure, links, reference coverage and README figures checked; site built with `python3 scripts/build_docs.py --site-dir site` and published to GitHub Pages from `main` once Pages is enabled |
| Fuzz | `fuzz.yml` | libFuzzer on protocol parsers; seed corpus replay on Linux, macOS and Windows |
| Interop | `interop.yml` | curl, `openssl s_client` and h2spec against PACE servers; BoGo and tlsfuzzer TLS conformance |
| QUIC interop matrix | `quic-interop.yml` | Six HTTP/3 checks on main pushes and PRs. Manual runs cover 220 cases. See the job summary for verdicts |
| QUIC interop controls | `quic-interop-controls.yml` | Manual cross-checks for migration, rebinding and 0-RTT across multiple peers |
| Package installation | `package.yml` | Default C++20 package, C++23 application using that package, explicit C++23 build, named modules and [standalone paced](../../apps/paced/README.md#using-pace-from-a-separate-build) in minimal and full configurations |
| Benchmark baseline | `baseline.yml` | Manual: every benchmark suite for one revision, raw results as artifacts |
| Network and runtime performance | `network-performance.yml`, `runtime-performance.yml` | Manual or on measurement branches: paired comparisons on hosted runners |

## Native execution

Every entry of the main matrix in `ci.yml` builds the runtime, TCP/UDP, every protocol the platform supports,
the tests and the tutorials, then runs `xmake test -v` and independent Python WebSocket peers. On Linux and macOS,
`python scripts/run_tutorials.py` then runs the complete programs of the tutorial chapters (`examples/tutorials/`)
on their fixed loopback ports and checks what each chapter promises. The executable's
ELF, PE or Mach-O header is checked against the requested CPU and word size before execution. In particular,
the ARM Windows job cannot pass by accidentally building an x64 executable and running it through Windows
emulation.

| OS / runner | Target | Compiler / standard | Protocols | I/O backend |
|---|---|---|---|---|
| Ubuntu 24.04 | x86_64 | GCC, C++20 and C++23 | All | epoll |
| Ubuntu 24.04 | x86_64 | GCC, C++20, `--uring=y` | All | io_uring |
| Ubuntu 24.04 | x86_64 | Clang, C++20 | All | epoll |
| Ubuntu 24.04 ARM | aarch64 | GCC, C++20 | All | epoll |
| Ubuntu 24.04 | i386, 32-bit process on x86_64 Linux | GCC multilib, C++20 | All | epoll |
| macOS 15 Intel | x86_64 | Apple Clang, C++20 | All | kqueue |
| macOS 15 | arm64 | Apple Clang, C++20 | All | kqueue |
| Windows 2025 | x64 | MSVC, C++20 | All | IOCP |
| Windows 2025 | x86 | MSVC, C++20 | All | WSAPoll |
| Windows 11 ARM | arm64 | MSVC, C++20 | All | IOCP |
| FreeBSD 14.3 VM | x86_64 | Clang, C++20 | All | kqueue |

“All” means HTTP1, WebSocket, TLS, DNS, QUIC, HTTP2 and HTTP3. Windows jobs also check that the removed
`--quic_backend`, `--http2_backend` and `--http3_backend` options fail with their replacement. The Windows ARM64 job also runs the independent
[OpenSSL diagnostic](windows-arm64-openssl.md) and keeps its symbols as an artifact.

Three more Linux jobs in `ci.yml` cover what the matrix does not:

- **Sanitizers**: every protocol in a debug build with ASan, UBSan and leak detection; any report is fatal.
- **Each module on its own**: the core alone, then TLS, DNS, QUIC, HTTP1, HTTP2, HTTP3, WebSocket and proxy each
  enabled on their own, and HTTP1, HTTP3 and WebSocket together without HTTP2, with `--header_check=y`, which
  compiles every public header in its own translation unit. A module that silently relies on another module, or a
  header that misses an include, fails here.
- **FreeBSD**: the FreeBSD row above runs in a VM, with the same tests, Python peers and benchmark checks.

The x86_64 GCC, Intel macOS, x64 Windows and FreeBSD entries additionally check benchmark checksums, result
schemas and instrumented-runtime counters (a second build with `--profiling=y`). These are small correctness
workloads: timing data is discarded.

HTTP/2 backpressure scenarios each have a 30-second watchdog. The deliberately small socket buffers can interact
with FreeBSD's TCP segmentation and delayed ACKs, so a single deadline shared by the entire growing suite could
expire while later scenarios were still progressing. The per-scenario bound keeps the same payloads, 4 KiB
buffer settings and correctness assertions. FreeBSD enables opt-in HTTP/2 tracing for failures; these are
correctness diagnostics, not performance measurements.

## Emulated Linux execution

In `portability.yml`, Ubuntu cross compilers build release executables with C++20. Explicit QEMU user emulators
then run every enabled test suite and tutorial, including loopback TCP/UDP, HTTP and WebSocket. There is no
implicit `binfmt_misc` setup. The runner verifies every executable's ELF machine type, word size and byte order
before running it.

| Target | Compiler prefix | Emulator | Word size / byte order |
|---|---|---|---|
| ARMv7 hard float | `arm-linux-gnueabihf-` | `qemu-arm` | 32-bit / little endian |
| RISC-V64 | `riscv64-linux-gnu-` | `qemu-riscv64` | 64-bit / little endian |
| PowerPC64 LE | `powerpc64le-linux-gnu-` | `qemu-ppc64le` | 64-bit / little endian |
| IBM Z / s390x | `s390x-linux-gnu-` | `qemu-s390x` | 64-bit / big endian |

These jobs cover the runtime, TCP/UDP, HTTP1 and WebSocket. They do not compile TLS, DNS, QUIC, HTTP2 or HTTP3.
QEMU translates CPU instructions and Linux system calls onto the host kernel; this exercises the target ABI and
byte order, but does not validate a physical target's kernel, hardware memory model or performance.

The local equivalent, after installing `g++-arm-linux-gnueabihf` and `qemu-user`, is:

```sh
export XMAKE_CONFIGDIR=/tmp/pace-armv7-ci-config
xmake f -c -p linux -a armv7 --toolchain=cross \
  --cross=arm-linux-gnueabihf- --bin=/usr/bin -m release \
  -o /tmp/pace-armv7-ci-build --cxxstandard=cxx20 \
  --http1=y --websocket=y --tls=n --dns=n --quic=n --http2=n --http3=n \
  --benchmarks=n --components=n --scaling=n --profiling=n --sanitizers=n \
  --examples=y --tests=y -y
xmake -y
python3 scripts/ci_portability.py --build-dir /tmp/pace-armv7-ci-build \
  --target armv7 --mode qemu-user --emulator qemu-arm \
  --sysroot /usr/arm-linux-gnueabihf --output /tmp/pace-armv7-ci.json
```

`portability.yml` also builds with MinGW GCC (MSYS2 UCRT64) on Windows 2025 and runs the core, HTTP1 and
WebSocket suites, the tutorials and the Python WebSocket peers natively. It is an additional compiler check
without optional third-party protocol dependencies, not a second full dependency matrix.

## Mobile SDK compilation only

| SDK / build host | Targets | Scope |
|---|---|---|
| Android NDK 27.3.13750724, API 30 / Ubuntu 24.04 | armeabi-v7a, arm64-v8a, x86_64 | Static libraries only |
| iOS SDK, minimum iOS 15 / macOS 15 | arm64 device and arm64 simulator | Static libraries only |

Both SDK checks compile every module, with OpenSSL built by xmake-repo's `openssl3` package. Every archive's
members are inspected to verify the expected ELF/Mach-O architecture. `package.yml` additionally installs PACE
through the repo-xmake recipe for Android arm64-v8a and iOS arm64 with `tls`, `quic`, `proxy` and `dns`, and links
the package consumer without running it. None of these jobs signs an application, launches a simulator, or runs
network tests. Device lifecycle, entitlements, sandbox restrictions and socket behavior
therefore remain unverified; these targets are not claimed as supported runtime platforms. WebAssembly and
32-bit Apple targets are omitted because the socket backends do not support them.

## Protocols and modern compilers

`quic-backends.yml` builds all protocols with GCC 15, GCC 16.2 and Clang 21, and runs the tests and tutorials.
GCC 16 and Clang 21 also build the named modules and run `pace_module_tests` across header and module
translation units. GCC 15 has an internal compiler error on imported inline coroutines. The Clang 21 job
also exercises loss and reordering, resumption, stateless reset, NAT rebinding, multipath failover, and qlog.

## Named modules

`modules.yml` builds `import pace` with Clang 18 and its module scanner in three configurations: the core alone
with C++20, the default modules (HTTP1 and WebSocket) with C++20, and every protocol with C++23. It runs the
enabled tests, including the cross-translation-unit ABI test.

## Style, static analysis and fuzzing

- `style.yml` installs the pinned clang-format 22.1.8 and runs `python scripts/format.py --check`, then
  `python scripts/generate_modules.py --check` to make sure the named module interfaces match
  `modules/exports.json`, `python scripts/check_exports.py` to make sure every namespace-scope name in a public
  header is exported or visibly internal (`detail`, `*_access`), and `python scripts/check_version.py` to make sure `set_version` in `xmake.lua` and the
  macros in `include/pace/version.hpp` name the same version. It then runs `python scripts/check_compile_fail.py`
  with the runner's GCC and Clang: every misuse in `tests/compile_fail/` must fail with the message it names and at
  most one error, and compile once repaired (see [customization points](../reference/customization-points.md)).
  Last, `python scripts/check_snippets.py --compile` compiles every complete program in the documentation and the
  tutorial excerpts in `examples/tutorials/excerpts/`, checks that each snippet marked `<!-- snippet: NAME -->` equals
  the region of the test or example that compiles it, and that each program marked `<!-- program: PATH -->` equals the
  file that CI builds and runs.
- `docs.yml` also runs `python scripts/check_reference.py`: every public header under `include/pace/` must be named
  by a reference page and every name in `modules/exports.json` shown in one, apart from the entries of
  `scripts/reference_allowlist.txt`, each with its reason.
- `tidy.yml` configures every protocol on Linux, exports compile commands and runs the pinned clang-tidy 22.1.8
  on every library source file in `src/` (with the headers they include), then on the lines of `include/` and
  `src/` that the change touches; any warning fails the job. `.clang-tidy` lists
  the checks and the reasons for the ones that are off.
- `fuzz.yml` builds protocol parser targets with libFuzzer, ASan and UBSan (Clang 21, `--fuzz=libfuzzer`)
  and fuzzes each for 60 seconds on pushes and pull requests and for
  30 minutes nightly. The working corpus is cached between runs and crash reproducers are uploaded as artifacts.
  Ubuntu 24.04, macOS 15 and Windows 2025 build standalone drivers (`--fuzz=replay`) to replay the seeds in
  `tests/fuzz/corpus`. Windows runs the corpus on WSAPoll and IOCP. Each driver has a 15-second limit and
  prints the seed path before each replay so the CI log identifies the active seed on timeout.

## Interoperability with external peers

`interop.yml` builds `pace_interop_server` with every protocol and runs `tests/interop/run_interop.py` against
it: curl over HTTP/1.1, HTTPS, h2c and h2, `openssl s_client`, and h2spec 2.6.0. h2spec runs in strict mode.
`tests/interop/peers.json` pins external peers. The HTTP/3 curl peer builds its own nghttp3, and the HTTP/2 job runs
h2load and nghttpx.

### QUIC Interop Runner

PACE runs the [upstream QUIC Interop Runner](https://github.com/quic-interop/quic-interop-runner)
in its own [GitHub Actions workflow](https://github.com/TabNahida/PACE/actions/workflows/quic-interop.yml).
`tests/interop/peers.json` pins the runner revision and the simulator and peer images.
Each run builds the PACE endpoint from the commit under test.

- On pushes to `main` and pull requests, PACE exchanges HTTP/3 requests with quic-go, ngtcp2 and quiche
  in both roles, for six checks.
- Selecting **Run workflow** adds MsQuic and picoquic and runs 22 functional cases in each direction,
  for 220 checks. This suite does not measure throughput.

The job summary groups verdicts by test and peer. Each cell shows the PACE client first and the PACE server
second. Pair jobs require every case to pass, so an unsupported verdict also makes the job red. The report
counts failures, unsupported cases and missing or invalid results separately. A failed pair alone cannot
identify the source of a failure. The separate `quic-interop-controls.yml` workflow tests multiple peers
against one another and leaves the pairwise verdicts intact.

The [full matrix from 2026-12-12](https://github.com/TabNahida/PACE/blob/main/tests/interop/quic/results/2026-12-12-ci.md)
links to the tested commit and run. To reproduce a report from the repository root, substitute the run ID,
commit and attempt below. Use `--suite http3` for a regular push or PR run.

```sh
run=48999104450
sha=d3995923c2d72e8fb402861890f20286ef0402aa
gh run download "$run" -R TabNahida/PACE -p 'qir-*-pace-*' -D "build/qir-$run"
python3 tests/interop/quic/report.py "build/qir-$run" --suite full --revision "$sha" --run "$run" --attempt 1
```

### TLS conformance

The `native-tls` job of `interop.yml` runs `tests/interop/native_tls.py` once each with OpenSSL 3.5, OpenSSL 4.0 and AWS-LC:

- **BoGo.** The pinned BoringSSL runner drives `pace_bogo_shim` through the positive handshakes and the negative
  families: downgrade, version negotiation and minimum versions, unexpected, malformed and trailing messages,
  client authentication and certificate verification, invalid signatures and key shares, renegotiation refusal,
  OCSP stapling, ECH (decoding errors and outer extensions included), PSK binders, resumption, 0-RTT, KeyUpdate,
  HelloRetryRequest and ChangeCipherSpec. `tests/interop/bogo-http1-alpn.patch` makes the runner negotiate
  HTTP/1.1 in server tests that enable early data, because PACE accepts TCP 0-RTT only there. The runner checks
  outcomes and the alerts PACE sends rather than BoringSSL's error strings (`-loose-errors`). `bogo_config.json`
  disables the cases PACE fails by design, each with its reason; a case that needs a shim flag PACE does not
  implement reports SKIP, and every case that runs must pass.
- **tlsfuzzer.** The script starts `pace_interop_server` and runs the TLS 1.3 conformance scripts listed in
  `native_tls.py` against its HTTPS endpoint, with the probes left out and why, and `test-tls13-post-handshake-auth`
  against the `native_pha` endpoints, which request a client certificate after reading `GET /secret`.
  tlsfuzzer's TLS 1.2 scripts are not run: they send no extended_master_secret, which PACE requires.

To run them locally, check out the commits that `peers.json` pins, apply the patch to BoringSSL, install
tlsfuzzer's `requirements.txt` in a virtual environment and run
`python tests/interop/native_tls.py <build directory> --bogo <boringssl>/ssl/test/runner --tlsfuzzer <tlsfuzzer>`.

## Performance workflows

`baseline.yml` is started by hand. It builds every benchmark suite for one tag, branch or commit on Linux x86_64,
Linux arm64 and macOS arm64, measures them with `scripts/run_baseline.py` and uploads the raw results. Hosted
runners are shared and noisy: compare these artifacts only with other runs of the same workflow, and use a quiet
local Linux machine for published numbers. `network-performance.yml` and `runtime-performance.yml` run paired
comparisons on each I/O backend, including FreeBSD, when started by hand or pushed to a measurement branch; they
too only produce artifacts and job summaries.

## Runtime and maintenance cost

Jobs cancel superseded runs, use read-only repository permissions and have bounded timeouts. Protocol dependency
caches are separated by OS, target architecture and compiler. The emulated and mobile jobs avoid third-party
protocol builds; benchmark-schema and profiling checks run once per primary desktop OS and FreeBSD. No job is
allowed to fail silently. Portability artifacts record the target, execution mode, inspected binary metadata and
passed functional checks; compile-only and metadata-only reports state explicitly that they ran no tests.

Runner labels and SDK selections were checked against the following official sources when the matrix was added:

- [xmake-repo workflows](https://github.com/xmake-io/xmake-repo/tree/dev/.github/workflows)
  provide the reference for native ARM, separate Apple architectures, cross
  compilers and mobile SDK jobs. PACE uses a smaller dependency matrix tailored
  to its epoll, kqueue and WSAPoll backends.
- [GitHub hosted runner reference](https://docs.github.com/en/actions/reference/runners/github-hosted-runners)
  lists the explicit Ubuntu 24.04 ARM, Windows 11 ARM and macOS 15 Intel labels.
- [Ubuntu 24.04 image contents](https://github.com/actions/runner-images/blob/main/images/ubuntu/Ubuntu2404-Readme.md)
  lists the Android SDK; the workflow installs the pinned NDK if the image does
  not already contain it.
- [QEMU user-mode documentation](https://www.qemu.org/docs/master/user/main.html)
  describes syscall translation and the limits of emulated execution.

## Explicit I/O backend coverage

One Linux native job builds `--uring=y` and runs the full suite with `PACE_IO_BACKEND=io_uring`. Windows x64 and
ARM64 explicitly select IOCP; x86 selects WSAPoll because the independent SDK probe rejects notification
registrations under WoW64. Backend tests verify the selected implementation, queue pressure, cancellation and
socket reuse. Gateway tests cover path containment, cache policy, pooling, balancing and deadlines. Remote
runners provide correctness results only. See [I/O backends](../reference/runtime/io-backends.md).
