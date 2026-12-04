# Platform support

[简体中文](platform-support.zh.md) · [Reference](README.md)

## Overview

PACE runs on Linux, macOS, FreeBSD and Windows, and builds for Android and iOS. On Windows, QUIC and HTTP/3 use the native QUIC engine. This page lists the supported platforms and compilers, what CI checks on each, the
I/O backend each one uses, and the platform-specific types and behavior of the public API.

| Platform | Architectures run in CI | Modules | I/O backends |
|:--|:--|:--|:--|
| Linux | x86_64, aarch64, i386 (32-bit process) | All | epoll (default), io_uring (`uring = true`) |
| macOS | x86_64, arm64 | All | kqueue |
| FreeBSD | x86_64 | All | kqueue |
| Windows (MSVC) | x64, x86, arm64 | All (native QUIC) | IOCP socket notifications, WSAPoll |
| Windows (MinGW) | x86_64 | Core, HTTP/1 and WebSocket tested | IOCP socket notifications, WSAPoll |
| Android (API 30) | None; armeabi-v7a, arm64-v8a and x86_64 compiled, arm64-v8a package linked | All except SOCKS5 GSS-API | epoll |
| iOS 15 | None; arm64 device and simulator compiled, device package linked | All | kqueue |

## Compilers

PACE is C++20 (C++23 and later can be selected with `--cxxstandard`). The supported minimum compilers are:

| Compiler | Minimum |
|:--|:--|
| GCC | 13 |
| Clang | 16 |
| Apple Clang | 16 (Xcode 16) |
| MSVC | 19.38 (Visual Studio 2022 17.8) |

`<pace/runtime/requirements.hpp>`, included by every PACE header, stops an older compiler or a pre-C++20 language
mode with an `#error` naming the requirement. The [Minimum compilers](../../.github/workflows/compilers.yml)
workflow builds every supported module with exactly these versions and runs the tests. GCC 12 compiles PACE but its
coroutines terminate the program when an exception crosses a suspension point, and no CI runner offers Apple Clang
15 any more, so neither is supported.

The other workflows build and test with the compilers of their runners:

| CI job | Compiler |
|:--|:--|
| Linux x86_64, aarch64, i386; C++20 and C++23 | GCC of Ubuntu 24.04 (GCC 13) |
| Linux x86_64 | Clang of Ubuntu 24.04 (Clang 18) |
| QUIC backends, three backends with every module | GCC 15, GCC 16.2, Clang 21 |
| C++ named modules | Clang 18 (module jobs), GCC 16 and Clang 21 (QUIC backend jobs) |
| macOS 15, x86_64 and arm64 | Apple Clang of the runner's default Xcode |
| FreeBSD 14.3 | the system Clang |
| Windows Server 2025 and Windows 11 ARM | MSVC of the runner's Visual Studio 2022 |
| Windows MinGW | GCC of MSYS2 UCRT64 |
| Linux armv7, riscv64, ppc64le, s390x (emulated) | Ubuntu 24.04 cross GCC |
| Android, iOS (compile only) | NDK 27 Clang, Xcode Clang |

C++ named modules (`modules = true`) additionally need Clang or GCC 16; see [build options](build-options.md).

## What CI checks

The [CI coverage guide](../contributing/ci.md) lists every job; in short:

- **Native execution, every module**: Linux x86_64 (GCC and Clang, C++20 and C++23, plus an io_uring job),
  Linux aarch64, Linux i386, macOS x86_64 and arm64, FreeBSD x86_64. Each builds, runs every test and tutorial, and
  runs independent Python WebSocket peers.
- **Native execution, every module with native QUIC**: Windows x64 (IOCP), x86 (WSAPoll) and arm64 (IOCP)
  with MSVC.
- **Native execution, core, HTTP/1 and WebSocket**: Windows x86_64 with MinGW.
- **Emulated execution, core, HTTP/1 and WebSocket**: Linux armv7, riscv64, ppc64le and s390x under QEMU user mode.
  These run on the host kernel and say nothing about native hardware or performance.
- **Compile only, every module**: Android (armeabi-v7a, arm64-v8a, x86_64; API 30) and iOS arm64 (device and
  simulator), with OpenSSL. The package workflow also installs PACE through the recipe for Android arm64-v8a and
  iOS arm64 with `tls`, `quic`, `proxy` and `dns` and links a consumer. Networking, application integration and
  device restrictions on these platforms are unverified.
- **Linux only**: AddressSanitizer, UndefinedBehaviorSanitizer and leak checks with every module; each module
  built and tested on its own with the [header check](build-options.md#header-self-containment-check); bidirectional QUIC
  transfers with external QUIC peers including ngtcp2.

Supported here means "built and tested as listed"; it does not imply equal performance. Published performance
numbers come from local Linux measurements; see [performance](../performance/README.md).

## I/O backends

Each `io_context` uses one I/O backend. With `io_backend::automatic` (the default) it picks:

| Platform | Automatic choice | Other choices |
|:--|:--|:--|
| Linux | epoll | io_uring, when built with `uring = true` |
| macOS, FreeBSD | kqueue | — |
| Windows, 64-bit | Overlapped IOCP with socket notifications on supported builds, otherwise WSAPoll | WSAPoll |
| Windows, 32-bit | WSAPoll | — |

The `PACE_IO_BACKEND` environment variable or an explicit constructor argument selects a backend; asking for one
the build does not have throws `std::system_error` with `std::errc::not_supported`. On Linux, if ring
setup fails in a build with io_uring, PACE selects epoll. See
[I/O backends](runtime/io-backends.md) for the selection rules and each backend's limits.

## Android and iOS

Applications link PACE as static libraries, for example into an Android `VpnService` library or an iOS Network
Extension. The package links the system libraries itself: on iOS the Security and CoreFoundation frameworks for
TLS, `libresolv` for DNS and the GSS framework for SOCKS5 GSS-API; on Android nothing beyond the NDK's C and C++
libraries. Two behaviors differ from the desktop platforms:

- **Trust roots.** iOS does not let PACE read the system anchors, so the system trust store asks the Security
  framework to evaluate the chain; Android reads the system CA directory, without user-installed CAs. See
  [TLS platform roots](tls/README.md#platform-roots).
- **DNS servers.** iOS reports the active network's servers through libresolv. Android does not report them to
  native code: call `dns::set_default_servers` with the servers from `LinkProperties`, or set
  `dns::resolver_options::servers`. See [DNS system configuration](dns/README.md#system-configuration).

io_uring and SOCKS5 GSS-API are not available on Android.

## POSIX-only features

- **io_uring** is Linux only; `uring = true` does nothing elsewhere, Android included.
- **Sanitizers** (`--sanitizers=y`) are not applied with MSVC.

## Native socket handles

`<pace/runtime/platform.hpp>` (included by `<pace/runtime.hpp>`) declares the portable handle type; the
declarations are on the [`io_context`](runtime/io-context.md) page. The platform facts:

| | POSIX | Windows |
|:--|:--|:--|
| `pace::native_socket_type` | `int` (a file descriptor) | `std::uintptr_t` (a `SOCKET`) |
| `pace::invalid_socket` | `-1` | `INVALID_SOCKET` (all bits set) |

- A Windows socket is pointer-sized: do not store it in an `int` or close it with POSIX `close`.
- `native_handle()` members lend the handle; they never transfer ownership. Raw readiness waits need a valid
  descriptor whose owner coordinates cancellation and closing with the context. On POSIX any pollable descriptor
  works (pipes, terminals, TUN devices); on Windows only Winsock sockets do, and `io_context::wait_handle` waits for
  kernel objects such as events and processes (see [Handles and signals](runtime/handles-and-signals.md)). PACE has
  no portable asynchronous file API.
- On Windows, PACE initializes Winsock (`WSAStartup` 2.2, once per process) before it creates its first socket or
  poller; applications do not call `WSAStartup` for PACE. PACE creates overlapped, non-inheritable sockets.
- On Windows, `<pace/runtime/platform.hpp>` includes `<winsock2.h>` and `<ws2tcpip.h>` and defines `NOMINMAX` and
  `WIN32_LEAN_AND_MEAN` if they are not defined yet, and leaves them defined; this stays so for every 1.x release.
  The `pace_runtime` target and the `pace` package define both, and `_WIN32_WINNT=0x0A00` (Windows 10), for their
  dependents, and link `ws2_32` and `bcrypt`. A translation unit that includes `<windows.h>` before any PACE header
  must define `NOMINMAX` first, because PACE's headers call `std::min`, `std::max` and `numeric_limits::max`. In
  your own platform code, include Winsock headers before any header that pulls in the legacy `<winsock.h>`.

## See also

- [Build options](build-options.md)
- [I/O backends](runtime/io-backends.md), [runtime](runtime/README.md), [networking](net/README.md)
- [QUIC](quic/README.md), [HTTP/3](http3/README.md)
- [CI coverage](../contributing/ci.md), [Windows ARM64 OpenSSL](../contributing/windows-arm64-openssl.md)
- [Architecture](../explanation/architecture.md)
