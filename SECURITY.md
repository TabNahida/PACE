# Security policy

[简体中文](SECURITY.zh.md)

## Supported versions

| Version | Supported |
|:--|:--|
| 1.x, from 1.0.0 | Yes: security fixes go into the latest 1.x release |
| 1.0.0 betas and release candidates | No: upgrade to 1.0.0 |
| 0.x | No |

## Reporting a vulnerability

Report vulnerabilities privately through GitHub: open the repository's
[Security tab](https://github.com/TabNahida/PACE/security) and choose **Report a vulnerability**, or go straight to
[a new advisory](https://github.com/TabNahida/PACE/security/advisories/new). Please do not open a public issue,
pull request or discussion for a vulnerability before it is fixed.

Include what you can of:

- the affected module (TLS, QUIC, HTTP/1, HTTP/2, HTTP/3, WebSocket, DNS, proxy, gateway, runtime) and the PACE
  version or commit;
- the build configuration: platform, compiler, crypto provider (OpenSSL or AWS-LC) and xmake options;
- what an attacker needs (a network position, a malicious peer, local configuration) and what they gain;
- a reproducer: a test, a fuzz input, a packet capture or the smallest program that shows the problem;
- a suggested fix, if you have one.

## What to expect

PACE is maintained by a small team. We aim to acknowledge a report promptly, to agree on its severity and a fix with
you, and to keep you informed until the fix is released. We cannot promise fixed response or fix times.

## Disclosure

We prefer coordinated disclosure: the fix is released first, then a GitHub security advisory describes the issue,
the affected versions and the fixed release, with a CVE where one applies. Reporters who want to be credited are
credited in the advisory. If a fix takes long, we agree on a disclosure date with you.

## Scope

In scope: the library code in this repository (`include/`, `src/`, `modules/`) and its build files, including
defaults that make an ordinary configuration unsafe. The [security model](docs/explanation/security.md) describes
what PACE defends against and what it leaves to applications.

Out of scope:

- vulnerabilities in dependencies such as OpenSSL, AWS-LC or the compression libraries; report those upstream (tell
  us too if PACE's use of them is affected);
- problems that need a protection the application turned off, such as `insecure_skip_verify` or
  `allow_open_relay`;
- volumetric denial of service that stays within PACE's documented limits;
- the examples, benchmarks and tests, unless the problem also affects the library.
