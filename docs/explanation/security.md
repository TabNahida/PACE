# Security model

[简体中文](security.zh.md) · [Explanation](README.md)

PACE terminates and originates TLS, QUIC, HTTP/1.1, HTTP/2, HTTP/3, WebSocket, DNS and proxy connections, so most
of the bytes it parses come from parties the application does not control. This page states what PACE protects,
whom it assumes it is up against, what it does about them by default and what it leaves to the application. To
report a vulnerability, follow [SECURITY.md](https://github.com/TabNahida/PACE/blob/main/SECURITY.md).

## Assets

- **Confidentiality and integrity of application data** carried over TLS, QUIC, DoT, DoH, DoQ, SOCKS5 with GSS-API
  protection and MASQUE tunnels.
- **Keys**: certificate private keys, session ticket keys, ECH keys, QUIC stateless-reset and address-token keys,
  TLS traffic secrets. PACE wipes the secrets it derives when it is done with them (`crypto::secret_buffer`).
- **Peer identity**: that a client talks to the server named in its URL, and that a server learns the authenticated
  identity of a client certificate when it asks for one.
- **Availability** of servers, proxies and gateways built on PACE: memory, file descriptors, CPU time and handler
  concurrency per connection and per process.
- **Routing decisions**: which virtual host, upstream or proxy destination a request reaches.

## Trust boundaries

| Input | Trusted? | Treatment |
|:--|:--|:--|
| Bytes from a network peer, including everything before and after a handshake | No | Parsed with explicit size, count and time limits; malformed input is a protocol error (`std::system_error`) that ends the stream or connection |
| DNS answers, Alt-Svc fields, HTTPS records, ECH configurations received from the network | No | Validated like any peer bytes; ECH retry configurations are used only when the server authenticated them |
| A PROXY protocol header | Only from `trusted_sources` | A peer outside the configured networks is dropped at accept; a trusted one must send a header |
| Local configuration: options structs, certificate and key files, `/etc/resolv.conf`, `/etc/hosts`, proxy environment variables | Yes, but parsed defensively | Invalid values throw `std::invalid_argument` when the object is created; files are parsed with the same care as peer input because they are often shared or generated |
| Application callbacks and handlers (`authorize`, `verify_peer`, `select_identity`, routes) | Yes | PACE calls them with validated inputs; what they decide is the application's policy |
| The crypto provider (OpenSSL 3 or AWS-LC), the operating system and the toolchain | Yes | PACE relies on them for primitives, certificate path building, randomness and socket semantics |

## Attackers

| Attacker | Capabilities | What PACE relies on |
|:--|:--|:--|
| Malicious client | Sends arbitrary bytes to a server, opens many connections and streams, stalls, resets, floods control frames | Parsing limits, per-connection resource bounds, timeouts and abuse counters (below) |
| Malicious server or upstream | Answers a client, proxy or gateway with arbitrary bytes, huge or endless bodies, informational responses, redirects | The same parsing limits on the client side, reply size limits, certificate verification for TLS peers |
| On-path attacker | Reads, drops, modifies and injects packets between the endpoints | TLS 1.3 and TLS 1.2 with AEAD suites only, certificate and host-name verification on by default, the TLS 1.3 downgrade sentinel, QUIC packet protection |
| Off-path attacker | Spoofs source addresses, guesses DNS transaction IDs, sends QUIC Initials from forged addresses | QUIC anti-amplification and address tokens, random DNS IDs and source ports, optional 0x20 case randomization, encrypted DNS |
| Malicious proxy hop or local network resolver | Sees or alters traffic it relays or answers | End-to-end TLS through proxies; DoT, DoH and DoQ authenticate the resolver in the strict profile |

## What PACE defends against

### Parsing

Every parser that reads peer bytes bounds what it accepts before it allocates, and rejects what the protocol does
not allow instead of guessing. Examples:

- HTTP/1 rejects ambiguous framing (Content-Length together with Transfer-Encoding, repeated or conflicting
  Content-Length, a transfer coding other than a single `chunked`) with 400 and closes the connection, so a
  request cannot be split differently by PACE and by an intermediary. A missing, repeated or malformed Host is a
  400. Obsolete line folding and control characters in field values, bare CR included, are rejected.
- HTTP/2 and HTTP/3 validate pseudo-headers, field names and values, and `:authority` with the same grammar as
  HTTP/1 Host; HPACK and QPACK bound their dynamic tables, decoded sizes and blocked streams.
- WebSocket requires masking from clients and forbids it from servers, validates UTF-8 text and close codes, and
  rejects reserved bits and extensions that were not negotiated.
- TLS rejects compression, renegotiation, unexpected post-handshake messages and TLS 1.2 without Extended Master
  Secret; handshake messages are capped at 2 MiB.
- QUIC drops Initials in datagrams under 1200 bytes, enforces connection ID and frame rules from RFC 9000 and
  checks Retry integrity tags.
- DNS rejects messages over 65535 bytes, compression loops and malformed SVCB and HTTPS parameters.

Each of these parsers has a fuzz target ([below](#how-pace-is-tested)).

### Resource bounds and their defaults

Defaults are finite; zero in a limit means "none allowed", not unlimited. The values below are the defaults of the
1.0 headers; the [protocol tuning guide](../guides/protocol-tuning.md) explains how to change them.

| Area | Default bounds |
|:--|:--|
| HTTP/1 server | Head 16 KiB and 100 fields; body 1 MiB (a larger Content-Length is refused before reading); trailers 8 KiB and 32 fields; chunk-size line 1 KiB; 65536 chunks; 1000 requests per connection; `header_timeout` 60 s (also the keep-alive idle limit); `request_timeout` 5 min; no `write_timeout`, so long streamed responses work |
| HTTP/2 | Decoded header 16 KiB and 100 fields; compressed field section 64 KiB in at most 16 HEADERS and CONTINUATION frames; HPACK table 4096 bytes; body 1 MiB, 8 MiB buffered per connection; 100 concurrent streams and handlers; per 1-second window at most 100 resets, 32 SETTINGS, 32 PINGs and 100 empty frames; 10 s to acknowledge SETTINGS; 256 KiB of queued output; idle 60 s; request 5 min |
| HTTP/3 | Header 16 KiB and 100 fields; body 1 MiB, 32 MiB buffered per connection; 32 concurrent streams and handlers; QPACK table 4096 bytes, 16 blocked streams and 256 KiB blocked bytes; 100 resets per second; 64 KiB on control streams; idle 60 s; request 5 min |
| HTTP clients | 8 informational responses at most; the same header and body limits as the servers; pooled connections idle out after 30 s |
| WebSocket | Upgrade head 16 KiB; frame 64 KiB; message 1 MiB; 1024 fragments per message; 1024 control frames per `receive()` |
| QUIC | Handshake 10 s; idle 30 s (the peer's shorter value wins); 64 bidirectional and 64 unidirectional streams; 256 KiB stream and 4 MiB connection windows (autotuned up to four times); 4 active connection IDs; 256 pending handshakes per listener; 128 queued outgoing datagrams |
| TLS | Handshake messages and transcript 2 MiB; 16 KiB record plaintext; a ticket ring of 65536 used early-data tickets |
| SOCKS5 server | 256 connections; handshake 30 s; greeting 257, authentication 65539 and request 262 bytes; relay idle 5 min; BIND 60 s; UDP idle 120 s |
| CONNECT-UDP (MASQUE) server | 256 sessions (503 beyond); setup 30 s; idle 120 s |
| DNS resolver | Whole lookup 5 s; 2 tries unless the platform says otherwise; 1232-byte EDNS buffer; TTLs capped at 1 hour; 512 cached entries |
| PROXY protocol | Off unless configured; header within 1 s and 4096 bytes |
| Gateway | Static files up to 8 MiB; reverse proxy 64 connections and 32 tunnels per upstream and worker, responses up to 8 MiB, 30 s exchange and idle timeouts, stream idle 60 s, tunnel idle 5 min |
| Blocking calls | 30 s budget unless `blocking_options` says otherwise |

Limits that depend on the application (a handler that streams forever, a tunnel the application keeps open, total
connections accepted by a QUIC listener) are the application's to bound, with `admit`, operation deadlines and
cancellation.

### Transport security defaults

- **Verification is on.** A client with no `tls::config::trust`, pin or `verify_peer` callback verifies the server
  against the platform roots and checks its name or IP address. `insecure_skip_verify` must be set explicitly, and a
  client still checks the name under a certificate or SPKI pin.
- **Certificate policy.** RSA and DSA keys need 2048 bits, EC keys 224 bits, and signatures at least 112 bits of
  security, so SHA-1 signatures fail; trust anchors are exempt. Partial wildcards are not matched.
- **Versions and algorithms.** `protocol_version::automatic` negotiates TLS 1.3 or 1.2; QUIC uses TLS 1.3 only.
  TLS 1.3 offers AES-128-GCM, AES-256-GCM and ChaCha20-Poly1305 and the groups X25519MLKEM768, X25519, P-256 and
  P-384. TLS 1.2 is limited to ECDHE with AEAD suites and requires Extended Master Secret; renegotiation and
  compression are not supported. A TLS 1.3-capable server sends the RFC 8446 downgrade sentinel.
- **Revocation.** PACE does not fetch CRLs or OCSP responses. With `request_ocsp` a stapled response must be valid
  and say "good"; a missing staple is accepted (soft fail).
- **ECH.** A client without ECH configurations sends a GREASE ECH extension. When the server rejects ECH with
  authenticated retry configurations, `tls::connect` retries once with them, without resumption or early data.
- **Encrypted DNS.** DoT, DoH and DoQ default to the strict privacy profile, which authenticates the resolver.

### Replay and 0-RTT

Early data is off: both endpoints must set `tls::config::max_early_data`. A server then accepts a ticket for early
data at most once per ticket ring (and refuses early data when the ring is full); `accept_early_data` adds a shared
check across workers. The HTTP/1 and HTTP/3 servers answer 425 Too Early to an early request, or one carrying
`Early-Data: 1`, unless its method is GET, HEAD or OPTIONS, and mark the requests they pass on with
`request::early_data`. HTTP/2 servers never accept early data. DoQ sends no early data unless `allow_early_data` is
set. Handlers must still treat early GET requests as replayable.

### Amplification and address validation

Until a QUIC server has validated a client's address it sends at most three times the bytes it received, and the
same credit applies to new paths after migration. `require_retry` makes a listener demand a Retry round trip
before it keeps state. Address tokens are sealed, bound to the client's address (Retry tokens also to the
connection IDs) and accepted for 30 seconds.

### Proxies and gateways

- **No open relay by accident.** A SOCKS5 server without authentication and without an `authorize` callback
  refuses to start unless it listens on a loopback address or `allow_open_relay` is set. Only CONNECT is enabled;
  BIND and UDP ASSOCIATE are opt-in. PACE does not filter private or loopback destinations itself: decide them in
  `authorize` (see [server policies](../reference/proxy/README.md#server-policies)).
- **CONNECT-UDP** denies every request when no `authenticate` callback is set.
- **httpoxy.** `proxy::chain::from_environment` ignores uppercase `HTTP_PROXY` while `REQUEST_METHOD` is set, so a
  CGI request cannot choose the proxy through its `Proxy` header (CVE-2016-5385).
- **Virtual hosts.** A request whose Host or `:authority` disagrees with the TLS server name is answered 421, as is
  one that matches no site on TLS.
- **Static files** never follow symbolic links or reparse points, refuse dot segments, encoded separators and
  dotfiles with 400, and do not serve anything outside their directory.
- **Reverse proxy** strips hop-by-hop fields, `Forwarded` and `X-Forwarded-*` from requests and verifies upstream
  TLS against the system roots by default.

### Constant-time comparisons

MACs, tokens and other secrets are compared with `crypto::constant_time_equal` (the provider's `CRYPTO_memcmp`).
Comparisons inside application callbacks, such as a SOCKS5 password check, are the application's.

## Out of scope

- **Side channels** other than the constant-time comparisons above: cache and power analysis, Spectre-class
  attacks, and timing of the crypto provider's primitives, which PACE inherits from OpenSSL or AWS-LC.
- **Volumetric denial of service**: floods that saturate bandwidth, CPU or connection tables with valid traffic.
  PACE bounds the cost of each connection and stream; it does not rate-limit the network.
- **Disabled protections**: `insecure_skip_verify`, `allow_open_relay`, a `verify_peer` callback that accepts
  everything, limits raised to unbounded values, or early data enabled for non-idempotent handlers.
- **Application logic**: authorization decisions in callbacks and handlers, what a handler does with request data,
  and the content served.
- **Compromised hosts**: an attacker who can read process memory, key files or the trust store.
- **Revocation freshness** beyond stapled OCSP, and certificate transparency enforcement.
- **Vulnerabilities in dependencies** (the crypto provider, compression libraries, the operating system), which
  should be reported upstream; PACE pins their versions in its build.

## Secure configuration

- Keep certificate verification on. To trust a private CA, add it with `trust_store::with_roots_from_pem_file` or a
  pin instead of disabling verification.
- Give every SOCKS5 or CONNECT-UDP server authentication or an `authorize` callback, and decide private,
  loopback and link-local destinations there.
- Enable PROXY protocol only behind a load balancer, with `trusted_sources` limited to it.
- Enable 0-RTT only for idempotent routes, share an `accept_early_data` check across workers, and keep the 425 rule.
- Use `require_retry` on QUIC listeners exposed to spoofed traffic, and bound accepted connections in the
  application.
- Rotate `tls::ticket_keys` (`rotate()`) and keep their lifetime short; share one ring between workers that serve the
  same name.
- Keep `request_timeout`, `header_timeout` and the HTTP/2 and HTTP/3 abuse limits; set `write_timeout` where
  responses are not meant to stream for long.
- Prefer encrypted DNS in the strict profile where the local network is not trusted.
- Build release binaries with the pinned crypto provider and keep it updated.

## How PACE is tested

- **Fuzzing.** The parsers that read peer bytes or configuration text are covered by libFuzzer targets in
  `tests/fuzz/`: HTTP/1 server and client, HTTP field and URL parsers, Alt-Svc, capsules, HPACK and HTTP/2 frames,
  an HTTP/2 server and client, QPACK and HTTP/3 frames, an HTTP/3 server over QUIC, WebSocket handshakes and frames
  on both sides, the static file service, PROXY protocol, SOCKS5 messages and GSS-API tokens, proxy URLs and
  templates, DNS messages, encrypted DNS framing, `resolv.conf` and hosts files, TLS records, ClientHello, both
  handshake roles, certificates and CertificateRequest, compressed certificates, OCSP staples, ECH configurations,
  key shares and key files, and QUIC packets, frames and transport parameters. Each target runs for 60 seconds on
  every push and pull request and for 30 minutes every night under ASan and UBSan; its seed corpus is replayed on
  Linux, macOS and Windows. See [CI](../contributing/ci.md#style-static-analysis-and-fuzzing).
- **Sanitizers.** The test suite runs under AddressSanitizer, UndefinedBehaviorSanitizer and LeakSanitizer in CI.
- **Interoperability.** curl, `openssl s_client`, h2spec in strict mode, h2load and nghttpx run against PACE in CI,
  and the QUIC interop runner's cases against independent implementations run on demand.
- **Static analysis.** clang-tidy runs over every source file; warnings fail the build.
- **Security reviews.** Before 1.0 the protocol modules were reviewed for the attack classes above (request
  smuggling, HTTP/2 rapid reset and CONTINUATION floods, QUIC amplification, TLS downgrade, open relays); each fix
  comes with a regression test or a fuzz seed. The independent reviews are summarized below.

## Independent reviews (1.0)

To be completed for the 1.0.0 release: the scope, findings and fixes of the independent reviews of the TLS, QUIC and
crypto modules.
