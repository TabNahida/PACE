# Windows ARM64 OpenSSL handshake diagnosis

[简体中文](windows-arm64-openssl.zh.md) · [Contributing](README.md) · [CI coverage](ci.md)

This is a functional correctness investigation, not a performance measurement.
The build correction it led to applies only to native Windows ARM64 and is now part of xmake-repo's `openssl3`
recipe ([xmake-io/xmake-repo#11401](https://github.com/xmake-io/xmake-repo/pull/11401)), so every platform uses the
upstream xmake package.

## Reproduction and captured failure

[CI run 40020194516, Windows ARM64 job 120642440161](https://github.com/TabNahida/PACE/actions/runs/40020194516/job/120642440161)
tested revision `75c0d326ed63e8e7a5c7e5a7bd7643a45139b036`.
OpenSSL reported `VC-WIN64-ARM`, static `/MT`, `/O2`, and `/Gs0`.
The PE architecture check confirmed an ARM64 executable.
The captured executable's SHA-256 is
`5c0f825e368c1691ecf546f1f7372f86a0fee3bc398aae99d0deb391afd524c1`.

`pace_openssl_diagnostic` links OpenSSL directly, without PACE sockets,
coroutines or TLS transport code. Its memory BIO client/server handshake
requires both certificate-chain and `localhost` hostname verification, then
checks application data and bidirectional `close_notify`.

| Independent process | Result before correction |
|---|---|
| RAND, SHA256, AES-GCM, X25519 import, P-256 key generation | Pass |
| Contexts, default trust paths, certificate and private-key loading | Pass |
| Legacy custom BIO callbacks with `BIO_read_ex` / `BIO_write_ex` | Pass |
| ML-KEM-768 generation, encapsulation and decapsulation | Pass |
| Default TLS handshake | Access violation |
| TLS 1.2 only / TLS 1.3 only | Access violation in both |
| TLS 1.3 with X25519 only / P-256 only | Access violation in both |

All five handshake variants captured the same first-chance exception:

```text
exception=0xc0000005  rva=0x86f20
operation=0 (read)   address=0x879
x0=0x1              lr=image+0x86f1c
tls_parse_all_extensions+0x10
```

The matching executable's disassembly contains:

```asm
; tls_parse_all_extensions, RVA 0x86f10
sub sp, sp, #0x60
mov x15, #1
bl  __chkstk                 ; RVA 0x86f18: overwrites x30/LR
sub sp, sp, x15, lsl #4      ; RVA 0x86f1c
ldr x8, [x0, #0x878]         ; RVA 0x86f20: captured fault
; ...
str x30, [sp, #0x60]         ; RVA 0x86f48: saves LR too late
; ... successful return path ...
ldr x30, [sp, #0x60]
; restore saved registers
mov w0, #1
add sp, sp, #0x70
ret
```

The stack-probe call precedes the first save of the caller's return address.
Consequently, the success return branches back into the function at
`image+0x86f1c`, with the integer result `1` in `x0`. The following load reads
`1 + 0x878 = 0x879`, exactly matching the captured exception. The repeated
`tls_parse_all_extensions+0xc` entries in the diagnostic stack are therefore
not evidence of recursive source-level calls.

## Build correction

xmake-repo's `openssl3` recipe changes the single `/Gs0 /GF /Gy` configuration entry to `/Gs4096 /GF /Gy` when it
builds for Windows ARM64 ([xmake-io/xmake-repo#11401](https://github.com/xmake-io/xmake-repo/pull/11401)). Until that
change was merged, PACE defined a `pace-openssl3-arm64` package in `xmake/packages.lua` that made the same
replacement under a distinct package identity, and the `pace` package in repo-xmake rejected OpenSSL on Windows
ARM64. Releases after 1.0.0-rc.1 use `openssl3` directly, and the repo-xmake recipe accepts OpenSSL there for
every 1.0 release. An OpenSSL 3.5.7 that an older recipe built for Windows ARM64
and that is still in the local package cache keeps `/Gs0`: remove it with `xrepo remove --all openssl3` before
rebuilding.

`/Gs4096` is Microsoft's normal stack-probe threshold. Large frames still
probe stack pages; `/GS`, `/O2`, TLS versions, certificate verification,
elliptic curves and post-quantum algorithms are unchanged. The rationale is
documented in Microsoft's [stack-checking option reference](https://learn.microsoft.com/en-us/cpp/build/reference/gs-control-stack-checking-calls)
and [ARM64 prologue/unwind reference](https://learn.microsoft.com/en-us/cpp/build/arm64-exception-handling).

## Native verification

[CI run 40021430370, Windows ARM64 job 120646677124](https://github.com/TabNahida/PACE/actions/runs/40021430370/job/120646677124)
passed at revision `ea6ca4141d64044ed0084bc75f224c5dad5c8321`. The dependency
was built under the new package identity. Its runtime compiler metadata
confirms `/Gs4096` and `/O2` with the same OpenSSL 3.5.7 `VC-WIN64-ARM` target.

All nine independent diagnostic processes passed, including every previously
failing handshake variant. All 20 ordinary native test targets passed,
including TLS, HTTP/2, HTTP extended tests, WebSocket and the TLS tutorial.
Independent Python/PACE WebSocket interoperability also passed. No TLS tests
were skipped or allowed to pass by ignoring failures.

The successful executable's SHA-256 is
`c18adb0e45790c0c3c5e93bfbce6b349fd6ffe2ab0458934dc12ac555d138ec3`.
Its `tls_parse_all_extensions` starts at RVA `0x845e0`:

```asm
sub sp, sp, #0x60
sub sp, sp, #0x10            ; no stack-probe call for this small frame
ldr x8, [x0, #0x878]
; ... register saves, with no BL/BLR before saving LR ...
str x30, [sp, #0x60]         ; RVA 0x84610: preserves caller's return address
```

Thus the machine-code defect identified in the failing executable is absent
in the successful executable. The independent diagnostic links no PACE
production objects, so concurrent changes to PACE's TLS transport cannot
explain this diagnostic's before/after result.

## Inspecting the evidence

The `windows-arm64` job of `ci.yml` runs the diagnostic with `scripts/ci_openssl_diagnostic.py` before the
ordinary tests and fails if any stage fails. It uploads per-stage stdout/stderr and `summary.json` in its
`functional-validation-windows-arm64` artifact, plus the executable, PDB and linker map in
`openssl-diagnostic-windows-arm64-symbols`. GitHub artifacts expire according
to the workflow retention period; the fault and relevant instructions are
preserved above.

```sh
gh run download 40020194516 --repo TabNahida/PACE \
  --name openssl-diagnostic-windows-arm64-symbols --dir arm64-before
llvm-objdump -d --start-address=0x140086f10 --stop-address=0x140087118 \
  arm64-before/build/ci/windows/arm64/release/pace_openssl_diagnostic.exe
```

For another build, use its own linker map to find the symbol; these addresses
belong only to the captured binary. The diagnostic's default-group handshake
remains part of ordinary `xmake test` on every TLS-enabled platform.
