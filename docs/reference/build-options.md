# Build options

[简体中文](build-options.zh.md) · [Reference](README.md)

## Package configs

Applications use PACE as an xmake package from xmake's official repository; each module is a config of the `pace`
package, the way Boost's libraries are:

```lua
set_languages("cxx20")
add_rules("mode.debug", "mode.release")
add_requires("pace", {configs = {tls = true, http2 = true}})

target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

| Config | Default | Effect |
|:--|:--|:--|
| `http_client` | `true` | Unified URL calls and per-origin pooling when any HTTP protocol is enabled |
| `http1` | `true` | HTTP/1.0 and HTTP/1.1, `http1::app` and the gateway services |
| `websocket` | `true` | WebSocket |
| `webtransport` | `true` | WebTransport over HTTP/3 when `http3` is enabled |
| `tls` | `false` | PACE TLS 1.2/1.3 and ECH; also adds the TLS forms of HTTP/1, HTTP/2 and WebSocket |
| `dns` | `false` | Native asynchronous DNS; the URL clients then resolve host names |
| `proxy` | `false` | SOCKS5 server and outbound proxy chains, enables DNS |
| `socks5_gssapi` | `false` | Enables the proxy with system Kerberos GSS-API or SSPI |
| `quic` | `false` | QUIC, enables PACE TLS |
| `http2` | `false` | HTTP/2 |
| `http3` | `false` | HTTP/3, enables QUIC |
| `crypto` | `"openssl"` | `"openssl"` (OpenSSL 3.5), `"openssl4"` (OpenSSL 4.0, from 1.1.0) or `"aws-lc"` |
| `certificate_compression` | `"none"` | TLS 1.3 certificate compression codecs: `"zlib"`, `"brotli"` and `"zstd"`, separated by commas in the server's order of preference, for example `"brotli,zlib"` |
| `uring` | `false` | Linux io_uring socket backend |
| `modules` | `false` | C++ named modules |
| `profiling` | `false` | Intrusive per-thread stage timings |
| `resource_profile` | `"throughput"` | [1.2 tutorial](../tutorial/18-resource-profiles.md) · `throughput`, `balanced`, `low-memory`, `low-cpu` |
| `cxxstandard` | `"cxx20"` | Optional language mode for compiling PACE itself. Accepts `"cxx20"`, `"cxx23"` or `"cxxlatest"` |

`add_packages("pace")` supplies the include path, the `PACE_HAS_<MODULE>` definitions, the libraries in link order
and the system libraries. The package installs one static library per enabled module (`libpace_http1.a` and so
on, as Boost installs `libboost_*`); applications never name them. `add_requires("pace 1.0.0", …)` pins a
release. The official xmake repository lists stable releases.

### Testing a prerelease or commit

[repo-xmake](https://github.com/TabNahida/repo-xmake) lists only stable releases. To test a prerelease,
specify its version without the leading `v`. The recipe fetches the matching Git tag.

```lua
add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")
add_requires("tab-repo@pace 1.5.0-beta.1", {alias = "pace"})
```

To pin a commit, replace `1.5.0-beta.1` with its full 40-character SHA. Keep your existing `configs`
alongside `alias` and continue to use `add_packages("pace")` in the target.

The [package workflow](../../.github/workflows/package.yml) installs every commit through its `packages/p/pace/xmake.lua`
recipe on Linux, macOS and Windows, and links a consumer for Android and iOS. A cross build selects the
platform as usual, for example `xmake f -p android --ndk=<path> --ndk_sdkver=30` or `xmake f -p iphoneos`; the
recipe supports Android and iOS from 1.0.0-beta.3 on.

### Choosing the C++ standard

PACE headers require C++20 or newer. Most applications can omit `cxxstandard`. In Xmake 3.1,
`set_languages("cxx23")` selects the application's language mode. It does not set the independent
`cxxstandard` option of an installed dependency. For example, a C++23 application can include the headers
and link the default C++20 package with a compatible toolchain.

For named modules or to compile inline functions and templates in the same language mode throughout,
share one value. Xmake caches the explicitly configured C++23 package separately.

```lua
local std = "cxx23"
set_languages(std)
add_requires("pace", {configs = {cxxstandard = std}})
```

The rest of this page covers building PACE from a source checkout: working on PACE, its tests, examples and
benchmarks.

Encrypted DNS requires `dns = true` and PACE TLS, enabled by `tls = true` or QUIC.
DoH adds `http2 = true, tls = true` or `http3 = true` (`PACE_HAS_DOH`). DoQ adds QUIC (`PACE_HAS_DOQ`).
The unified client uses HTTP/3 discovery when both HTTP/3 and TCP TLS are built. Add `dns = true` to
discover HTTP/3 and TCP routes through HTTPS records. TCP TLS and QUIC share `tls::config`. HTTP/3 can apply ECH settings from DNS. An ECH-only binding requires a compatible transport. With both HTTP versions
built, DoH can race HTTP/3 against TLS over HTTP/2. DoH client certificates use HTTP/2.
See the [DNS](dns/README.md) and [client](http/clients.md) references.

## Overview

PACE builds with [xmake](https://xmake.io) 2.9.8 or newer (CI uses 3.0.9 and 3.1.1). Options are set with
`xmake f` and kept until the next `xmake f`; `-c` clears the previous configuration first. The library options
have the same names as the package configs.

```sh
xmake f -c -m release --tls=y --http2=y -y
xmake -y
xmake test -v
```

The build is described in these files:

| File | Contents |
|:--|:--|
| [`xmake.lua`](../../xmake.lua) | Project, language standard, sanitizer and fuzz flags, the includes below |
| [`xmake/options.lua`](../../xmake/options.lua) | The library options |
| [`xmake/packages.lua`](../../xmake/packages.lua) | Pinned third-party packages |
| [`xmake/targets.lua`](../../xmake/targets.lua) | One library target per module, and the aggregate `pace` |
| [`xmake/modules.lua`](../../xmake/modules.lua) | The C++ named module target `pace_module` |
| [`xmake/checks.lua`](../../xmake/checks.lua) | The header self-containment check |
| [`xmake/tests.lua`](../../xmake/tests.lua), [`examples.lua`](../../xmake/examples.lua), [`benchmarks.lua`](../../xmake/benchmarks.lua), [`fuzz.lua`](../../xmake/fuzz.lua) | Tests, examples, benchmarks and fuzzers, each with its own options |

Build modes are `debug`, `release` and `releasedbg` (`-m`). The runtime and networking modules need no
third-party library; each optional module adds only its own packages.

## Library options

| Option | Default | Effect |
|:--|:--|:--|
| `--http_client=y/n` | `y` | Build the unified HTTP client |
| `--http_request_cache=y/n` | `y` | Allow reuse of decoded request fields and encoded response headers. With `n`, PACE parses each HTTP/1 request and decodes each HTTP/2 and HTTP/3 field section independently, then generates length fields and framing for each response. Constant fields, Date, HPACK and QPACK tables, scratch storage, route lookup hints and static file contents and metadata remain reusable. |
| `--http1=y/n` | `y` | HTTP/1.0 and HTTP/1.1 module, including [`http::app` and the gateway services](../tutorial/19-gateway.md) (`pace_http1`) |
| `--websocket=y/n` | `y` | WebSocket module (`pace_websocket`) |
| `--p2p=y/n` | `n` | [Standalone P2P](p2p/README.md) with UDP ICE, TURN/UDP and direct TCP. Checks use crypto. Application traffic can be plaintext. |
| `--webrtc=y/n` | `n` | Experimental SDP, mDNS, ICE, DTLS 1.2 and [ordered, unordered and partially reliable DataChannels](webrtc/README.md). Builds P2P and DNS without requiring TLS or HTTP. See the [local browser example](../../examples/webrtc/README.md). |
| `--webtransport=y/n` | `y` | WebTransport module (`pace_webtransport`), built when `--http3=y` |
| `--tls=y/n` | `n` | PACE TLS 1.2/1.3, ECH and HTTPS (`pace_tls`); also adds the TLS forms of HTTP/1, HTTP/2 and WebSocket |
| `--dns=y/n` | `n` | Asynchronous native DNS (`pace_dns`); the URL clients then resolve host names |
| `--quic=y/n` | `n` | QUIC (`pace_quic`), enables PACE TLS |
| `--http2=y/n` | `n` | HTTP/2 (`pace_http2`); HTTPS needs `--tls=y` as well |
| `--http3=y/n` | `n` | HTTP/3 (`pace_http3`), enables QUIC |
| `--proxy=y/n` | `n` | SOCKS5 server and outbound proxy chains (`pace_proxy`), enables DNS |
| `--socks5_gssapi=y/n` | `n` | Kerberos GSS-API or SSPI authentication for SOCKS5, enables the proxy |
| `--mldsa_backend=native/botan` | `native` | Selects only the deterministic ML-DSA-65 signer. Requires TLS, QUIC, P2P or WebRTC. |
| `--crypto=openssl/openssl4/aws-lc` | `openssl` | Cryptography provider for PACE TLS and P2P (`pace_crypto`) |
| `--certificate_compression=none/<codecs>` | `none` | TLS 1.3 certificate compression codecs, comma-separated in the server's order of preference: `zlib`, `brotli`, `zstd` |
| `--cxxstandard=cxx20/cxx23/cxxlatest` | `cxx20` | C++ language standard |
| `--modules=y/n` | `n` | Build the C++ named modules (`pace_module`) |
| `--sanitizers=y/n` | `n` | AddressSanitizer and UndefinedBehaviorSanitizer |
| `--resource_profile=throughput/low-memory/low-cpu/balanced` | `throughput` | [Default resource profile](runtime/io-context.md#resource-profiles), overridable per context |
| `--profiling=y/n` | `n` | Intrusive per-thread stage timings, for diagnostics only |
| `--uring=y/n` | `n` | Linux io_uring socket backend (liburing) |
| `--fuzz=none/libfuzzer/replay` | `none` | Fuzz targets |
| `--header_check=y/n` | `n` | Compile every public header on its own |

Each enabled module defines `PACE_HAS_<MODULE>` for dependent targets, including `PACE_HAS_QUIC`,
`PACE_HAS_HTTP2` and `PACE_HAS_HTTP3`. Enabling `--quic=y` or `--http3=y` builds PACE TLS with the
selected OpenSSL or AWS-LC provider. Enabling DNS and PACE TLS defines `PACE_HAS_DNS_ENCRYPTED`.
See [platform support](platform-support.md) and the [DNS over TLS reference](dns/README.md#dns-over-tls).

To build only the runtime and networking, turn off the modules that are on by default:

```sh
xmake f -c -m release --http1=n --websocket=n -y
```

To build everything:

```sh
xmake f -c -m release --tls=y --dns=y --quic=y --http2=y --http3=y -y
```

### Packages

xmake fetches these pinned versions the first time an option needs them, which can need network access:

| Package | Version | Needed by |
|:--|:--|:--|
| Botan | 3.14.0 | Only for `--mldsa_backend=botan` |
| OpenSSL, AWS-LC | 3.5.7 (4.0.3 with `openssl4`), 5.12.0 | Crypto and X.509 for PACE TLS, selected by `crypto` |
| liburing | 2.12 | `--uring` on Linux |
| zlib, Brotli, Zstandard | 1.3.2, 1.2.1, 1.5.7 | The codecs named in `--certificate_compression` |
| doctest | 2.5.3 | `--tests` (test executables only) |
| Asio, libuv | 1.34.2, 1.52.1 | `--benchmarks` (comparison benchmarks only) |

On Windows ARM64, xmake-repo's `openssl3` recipe builds OpenSSL with corrected stack-probe flags. See
[Windows ARM64 OpenSSL](../contributing/windows-arm64-openssl.md).

`openssl` stays on the OpenSSL 3.5 long-term support release. `openssl4` is for applications that already link
OpenSSL 4 and need PACE to use the same libcrypto; CI tests it on Linux and macOS only. The build refuses it on
Windows ARM64, where the `openssl4` recipe does not carry the stack-probe correction.

## Targets

These are the targets of a source build. Package users link `add_packages("pace")` and never name them.

| Target | Kind | Contents | Depends on | Packages |
|:--|:--|:--|:--|:--|
| `pace_runtime` | static | Tasks, `io_context`, timers, cancellation, structured concurrency, workers | — | liburing with `--uring` |
| `pace_net` | static | TCP, UDP, addresses, stream helpers | `pace_runtime` | — |
| `pace_http` | static | HTTP messages and router | `pace_net` | — |
| `pace_crypto` | static | Crypto and X.509 | — | OpenSSL or AWS-LC libcrypto |
| `pace_tls` | static | TLS records, handshakes and streams | `pace_net`, `pace_crypto` | — |
| `pace_dns` | static | DNS resolver | `pace_net` | — |
| `pace_dns_encrypted` | static | DoT, DoH and DoQ clients | `pace_dns`, `pace_tls`, and the enabled HTTP/2 + TLS, HTTP/3 or QUIC transport | — |
| `pace_quic` | static | QUIC | `pace_net`, `pace_tls` | — |
| `pace_http1` | static | HTTP/1, `http1::app`, gateway | `pace_net`, `pace_http`, and `pace_proxy`, `pace_tls`, `pace_dns`, `pace_http2`, `pace_http3` when enabled | — |
| `pace_http2` | static | HTTP/2 | `pace_net`, `pace_http`, and `pace_tls`, `pace_dns` when enabled | — |
| `pace_http3` | static | HTTP/3 | `pace_net`, `pace_http`, `pace_quic`, and `pace_dns` when enabled | — |
| `pace_proxy` | static | SOCKS5, HTTP CONNECT, CONNECT-UDP, CONNECT-IP, outbound proxy chains, and the proxy-aware HTTP/2 and HTTP/3 URL adapters | `pace_net`, `pace_dns`, `pace_http`, and `pace_tls`, `pace_http2`, `pace_http3` when enabled | — |
| `pace_http_client` | static | Unified URL client and per-origin pooling | `pace_net`, `pace_http`, and the enabled HTTP, DNS, TLS and proxy modules | — |
| `pace_websocket` | static | WebSocket | `pace_net`, `pace_http`, and `pace_proxy`, `pace_tls`, `pace_http2`, `pace_http3` when enabled | — |
| `pace_p2p` | static | UDP candidate gathering, checks and nomination, direct TCP | `pace_net`, `pace_crypto` | — |
| `pace_webrtc` | static | WebRTC signaling, mDNS, ICE, DTLS, SCTP and DCEP | `pace_p2p`, `pace_dns` | — |
| `pace_webtransport` | static | WebTransport over HTTP/3 | `pace_net`, `pace_http`, `pace_quic`, `pace_http3`, and `pace_proxy`, `pace_tls`, `pace_dns` when enabled | — |
| `pace` | header-only | Every enabled module, and `<pace/pace.hpp>` | all of the above that are enabled | — |
| `pace_module` | static | C++ named modules (with `--modules=y`) | `pace` | — |

A module target compiles only `src/<module>/`, installs only its own headers (`include/pace/<module>/` and the
umbrella `<pace/<module>.hpp>`) and links only the modules and packages it needs. `xmake build pace_tls` builds the
runtime, networking and TLS and nothing else. Selecting `pace_net` never links OpenSSL or HTTP code, even
when another target in the same project enables them. There is no single `libpace.a`: a manual link line must name
each module it uses and their dependencies.

Dependencies are public: a target that depends on a module inherits its include paths, defines, packages and
system libraries (`pthread` on POSIX; `ws2_32` and `bcrypt` on Windows).

## Depending on one module from source

Inside this repository (tests, examples, benchmarks), or in a project that includes the checkout, depend on the
narrowest target you use and include its umbrella header:

```lua
target("my_application")
    set_kind("binary")
    add_files("main.cpp")
    add_deps("pace_http2")       -- or "pace" for every enabled module
```

```cpp
#include <pace/http2.hpp>        // or <pace/pace.hpp> for every enabled module
```

The module must be enabled when configuring (`--http2=y` here). To build PACE as part of another xmake project
instead of installing the package, keep its checkout in your tree and include its root file, which loads its own build files and keeps its paths
anchored to the checkout:

```lua
set_project("my_pace_application")
set_languages("cxx20")
add_rules("mode.debug", "mode.release")

includes("third_party/PACE")

target("my_application")
    set_kind("binary")
    add_files("main.cpp")
    add_deps("pace")
```

Configure `--tests=n --examples=n` when you need only the libraries. The library is C++ ABI code, not a stable C
ABI: build it with the same toolchain and options (including profiling) as the application.

### Independent configurations

xmake keeps one configuration per project directory. `-o <dir>` only changes where outputs go. For several
configurations side by side, give each its own `XMAKE_CONFIGDIR` and use it for every command:

```sh
export XMAKE_CONFIGDIR="$PWD/build/core-config"
xmake f -c -m release -o build/core --http1=n --websocket=n -y
xmake -y
xmake test -v
```

Unset `XMAKE_CONFIGDIR` to return to the default configuration.

## C++ named modules

`--modules=y` builds `pace_module`, which provides one named module per library module: `pace.runtime`,
`pace.net`, `pace.crypto`, `pace.tls`, `pace.dns`, `pace.quic`, `pace.http`, `pace.http1`, `pace.http2`,
`pace.http3`, `pace.http_client`, `pace.websocket`, `pace.p2p`, `pace.webrtc`, `pace.webtransport`, `pace.proxy`, `pace.gateway`, and `pace` for all of them. Each module exports only its own names, so a program
that uses TCP imports both:

```cpp
import pace.runtime;
import pace.net;
```

`import pace;` is the equivalent of `#include <pace/pace.hpp>`. A module whose library is disabled still exists
and exports nothing. The module interfaces in `modules/` are generated from `modules/exports.json` by
`scripts/generate_modules.py`. They wrap the ordinary headers and libraries, so module and header consumers share
one ABI and can be mixed in one program. Modules export no macros: for `PACE_VERSION_*`, include
`<pace/version.hpp>` before the imports ([version](runtime/version.md)).

Depend on `pace_module` instead of `pace`. As a package, set `modules = true` and enable module scanning for the
target that imports PACE; the package carries every interface file:

```lua
add_requires("pace", {configs = {modules = true}})

target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
    set_policy("build.c++.modules", true)
```

Named modules need Clang (CI uses Clang 18 and 21) or GCC 16 or newer;
GCC 15 and older stop with an error, because of a compiler defect with coroutines in modules. Headers remain the
primary interface; the default build never runs a module scanner.

## Header self-containment check

`--header_check=y` adds `pace_header_check`, which compiles every header under `include/pace/` in its own
translation unit, so a header that relies on an include it does not make fails here rather than in a consumer.
Headers of disabled modules compile to nothing. Build it with every module enabled:

```sh
xmake f -c -m release -o build/hc --tls=y --dns=y --quic=y --http2=y --http3=y --header_check=y -y
xmake -y
```

CI also builds each module on its own with the check enabled, which catches a module that silently relies on
another one.

## Sanitizers

`--sanitizers=y` compiles and links every target, the libraries included, with
`-fsanitize=address,undefined -fno-omit-frame-pointer`. It has no effect on the `windows` (MSVC) platform. Use a debug build and make
failures fatal:

```sh
xmake f -c -m debug -o build/asan --sanitizers=y -y
xmake -y
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 xmake test -v
```

## Profiling

`--profiling=y` defines `PACE_ENABLE_PROFILING` for `pace_runtime` and everything that depends on it, and records
per-thread stage timings. It adds overhead: use a separate build directory, and keep it off for performance
comparisons. Applications must be built with the same setting as the library.

## io_uring

`--uring=y` on Linux links liburing into `pace_runtime` and defines `PACE_HAS_IO_URING`. On other platforms the
option does nothing. Enabling it does not change the default backend, which stays epoll: select io_uring with
`PACE_IO_BACKEND=io_uring` or an explicit `io_context` constructor argument. See
[I/O backends](runtime/io-backends.md).

## Fuzzing

`--fuzz=libfuzzer` (Clang with libFuzzer) builds the fuzz targets in `tests/fuzz/` for every enabled module, one
`pace_fuzz_<name>` binary per parser or protocol endpoint, and instruments the library code with ASan and UBSan as
well. The [security model](../explanation/security.md#how-pace-is-tested) lists what they cover. `--fuzz=replay` builds the same
targets with a small driver that replays input files, so any toolchain can run the corpus as a regression test.
In both modes `xmake test` replays the seed corpus in `tests/fuzz/corpus/`.

```sh
xmake f -c -m debug -o build/fuzz --toolchain=clang --fuzz=libfuzzer -y
xmake -y
xmake run pace_fuzz_http1_server tests/fuzz/corpus/http1_server
```

## Tests, examples and benchmarks

| Option | Default | Builds |
|:--|:--|:--|
| `--tests=y/n` | `y` | doctest executables (`pace_*_tests`) for the enabled modules, and `pace_interop_server` for external interop peers |
| `--libssl_test_peers=y/n` | `y` | With `--tests=y`, enable in-process libssl peers and the OpenSSL diagnostic |
| `--examples=y/n` | `y` | `echo_server`, `http_server` and the `tutorial_*` programs of the enabled modules; with `--tests=y` the tutorials also run as tests |
| `--benchmarks=y/n` | `n` | TCP comparison against standalone Asio and libuv (`pace_bench`) |
| `--components=y/n` | `n` | PACE component microbenchmarks |
| `--scaling=y/n` | `n` | Worker-count and execution-mode scaling benchmarks |
| `--protocol_benchmarks=y/n` | `n` | HTTP, WebSocket and protocol probes for the enabled modules |

`xmake test -v` runs every test executable and tutorial that was built. Benchmark methodology is in
[performance](../performance/README.md).

## See also

- [Platform support](platform-support.md)
- [I/O backends](runtime/io-backends.md)
- [Install and first program](../tutorial/01-install-and-first-program.md)
- [CI coverage](../contributing/ci.md)
