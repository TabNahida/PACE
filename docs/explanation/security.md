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
| `Forwarded` and `X-Forwarded-*` request fields | Only from a reverse proxy's `trusted_proxies` | A reverse proxy removes them, or replaces them with its own view of the client; it extends them only for a peer in `trusted_proxies` |
| Local configuration: options structs, certificate and key files, `/etc/resolv.conf`, `/etc/hosts`, proxy environment variables | Yes, but parsed defensively | Invalid values throw `std::invalid_argument` when the object is created; files are parsed with the same care as peer input because they are often shared or generated |
| Application callbacks and handlers (`authorize`, `verify_peer`, `select_identity`, routes) | Yes | PACE calls them with validated inputs; what they decide is the application's policy |
| The crypto provider (OpenSSL 3.5, OpenSSL 4 or AWS-LC), the operating system and the toolchain | Yes | PACE relies on them for primitives, certificate path building, randomness and socket semantics |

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
  Secret. Until the peer's hello arrives, any other handshake message is refused as soon as its type does, and a
  ClientHello or ServerHello is capped at 128 KiB. A server buffers a message above that only for a client
  Certificate it asked for, in the handshake or after it, up to 2 MiB; every other message from a client is capped at
  128 KiB. A client takes up to 2 MiB for each of the server's other handshake messages. The same caps apply to
  TLS in QUIC, at the Handshake level.
- QUIC drops client Initials in datagrams under 1200 bytes, enforces connection ID and frame rules from RFC 9000,
  bounds CRYPTO and out-of-order STREAM reassembly, and checks Retry integrity tags.
- DNS rejects messages over 65535 bytes, compression loops and malformed SVCB and HTTPS parameters.

Each of these parsers has a fuzz target ([below](#how-pace-is-tested)).

### Resource bounds and their defaults

Defaults are finite; zero in a limit means "none allowed", not unlimited. The values below are the defaults of the
1.0 headers; the [protocol tuning guide](../guides/protocol-tuning.md) explains how to change them.

| Area | Default bounds |
|:--|:--|
| HTTP/1 server | Head 16 KiB and 100 fields; body 1 MiB (a larger Content-Length is refused before reading); trailers 8 KiB and 32 fields; chunk-size line 1 KiB; 65536 chunks; 1000 requests per connection; `header_timeout` 60 s (also the keep-alive idle limit); `request_timeout` 5 min; `send_timeout` 60 s without write progress, which does not cut off long streamed responses |
| HTTP/2 | Decoded header 16 KiB and 100 fields; compressed field section 64 KiB in at most 16 HEADERS and CONTINUATION frames; HPACK table 4096 bytes; body 1 MiB, 8 MiB buffered per connection; 100 concurrent streams and handlers; per 1-second window at most 100 resets, 32 SETTINGS, 32 PINGs and 100 empty frames; 10 s to acknowledge SETTINGS; 256 KiB of queued output; idle 60 s; request 5 min |
| HTTP/3 | Header 16 KiB and 100 fields; body 1 MiB, 32 MiB buffered per connection; 32 concurrent streams and handlers; QPACK table 4096 bytes, 16 blocked streams and 256 KiB blocked bytes; 100 resets per second; 64 KiB on control streams; idle 60 s; request 5 min |
| HTTP clients | 8 informational responses at most; the same header and body limits as the servers; pooled connections idle out after 30 s |
| WebSocket | Upgrade head 16 KiB; frame 64 KiB; message 1 MiB; 1024 fragments per message; 1024 control frames per `receive()` |
| QUIC | Handshake 10 s; idle 30 s (the peer's shorter value wins); 64 bidirectional and 64 unidirectional streams; 256 KiB stream and 4 MiB connection windows (autotuned up to four times); 4 active connection IDs; 256 handshakes in progress and 256 completed connections waiting for `accept()` per listener, with a Retry once 64 handshakes come from unvalidated addresses; CRYPTO data 128 KiB at the Initial and 1-RTT levels and 2 MiB at Handshake (on a server, 128 KiB unless it asked for a client certificate); 8192 out-of-order STREAM fragments per connection; 32 unacknowledged connection ID retirements per path; 128 queued outgoing datagrams |
| TLS | ClientHello, ServerHello and every other client handshake message 128 KiB, except a client Certificate the server asked for; other handshake messages and the transcript 2 MiB; 16 KiB record plaintext; 32 empty records, compatibility ChangeCipherSpec records or KeyUpdates in a row; Brotli-compressed certificates decoded within twice their declared size, rounded up to a power of two, plus 3 MiB; a single-use record of 65536 early-data tickets, each kept for at most 20 s |
| SOCKS5 server | 256 connections; handshake 30 s; greeting 257, authentication 65539 and request 262 bytes; relay idle 5 min; BIND 60 s; UDP idle 120 s |
| CONNECT-UDP (MASQUE) server | 256 sessions (503 beyond); setup 30 s; idle 120 s |
| CONNECT-IP server | 256 tunnels (503 beyond); DNS setup 30 s; idle 120 s; 16 received packets waiting; 256 entries per capsule; 10 ICMP errors per second |
| WebTransport | 256 sessions per handler (429 beyond); one session per HTTP/3 connection; 64 peer streams waiting for `accept_stream()` and 16 streams of sessions not yet seen per connection (reset with `WT_BUFFERED_STREAM_REJECTED` beyond); 16 received datagrams waiting; close message 1024 bytes |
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
  client still checks the name and the leaf's validity period under a certificate or SPKI pin or a `verify_peer`
  callback; an empty peer name there needs `allow_empty_peer_name`.
- **Certificate policy.** RSA and DSA keys need 2048 bits, EC keys 224 bits, and signatures at least 112 bits of
  security, so SHA-1 signatures fail; trust anchors are exempt. Names match subject alternative names only, never the common name; partial wildcards
  and peer names with a leading dot are not matched. A server that requests client certificates must configure how
  to verify them; it never uses the system roots by default. The same applies to TLS 1.3 post-handshake client
  authentication (`post_handshake_auth`), which both sides must enable. It runs over TCP only, never on an HTTP/2
  connection (RFC 8740) or over QUIC (RFC 9001), and each request uses a fresh context, so a recorded answer cannot be
  replayed; a client sends nothing to a server that asks without its consent and bounds requests between application
  records, as it does KeyUpdates.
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

Early data is off: both endpoints must set `tls::config::max_early_data`. A server then accepts the early
data of a ClientHello at most once per ticket ring: the ring remembers the ticket until a replay would fail the
ticket age check, at most 20 s (and refuses early data when the ring is full). `accept_early_data` adds a check
against a store outside the ring. The HTTP/1 and HTTP/3 servers answer 425 Too Early to an early request, or one carrying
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
- **CONNECT-IP** denies every request when neither `authenticate` nor `authorize` is set. A tunnel checks every packet
  in both directions against the addresses the two ends assigned, the routes they advertised and, on the proxy, the
  request's `{target}` and `{ipproto}` scope, so a client cannot spoof a source address or reach a destination the
  proxy did not route (BCP 38, RFC 9484 sections 7.2 and 11). On the proxy only the proxy's own assignments and
  routes count; a client's `ADDRESS_ASSIGN` and `ROUTE_ADVERTISEMENT` widen the checks only when the application
  approves them (`approve_client_addresses`, `approve_client_routes`). Refused packets are dropped and answered with
  rate-limited ICMP. The proxy creates no interface and forwards nothing by itself: the application's `handle`
  decides where packets go.
- **WebTransport** servers check `Origin` (by default it must be `https://` with the request's own authority, so a
  browser page from another site cannot open a session), then the optional `authorize` callback. A WebTransport
  route accepts any client that passes these; add `authorize` (or a token check in the session handler) before
  exposing it beyond a browser application. Without WebTransport flow control a connection carries one session, so
  one client cannot open many sessions on a connection.
- **httpoxy.** `proxy::chain::from_environment` ignores uppercase `HTTP_PROXY` while `REQUEST_METHOD` is set, so a
  CGI request cannot choose the proxy through its `Proxy` header (CVE-2016-5385). On Windows, where environment
  names ignore case, it ignores `http_proxy` too.
- **Virtual hosts.** A request whose Host or `:authority` disagrees with the TLS server name is answered 421, as is
  one that matches no site on TLS.
- **Static files** never follow symbolic links or reparse points, refuse dot segments, encoded separators,
  names that are not UTF-8 and dotfiles with 400, and do not serve anything outside their directory. On Windows
  the dotfile rule also covers 8.3 short names. Without the local cache, every request reads the whole file from
  disk and copies it into the response, up to `max_file_bytes` (8 MiB); a cache hit still copies it. Size that
  limit and the connection limits together.
- **Reverse proxy** strips hop-by-hop fields, `Forwarded` and `X-Forwarded-*` from requests and verifies upstream
  TLS against the system roots by default. With `forwarded` set it adds its own `Forwarded` or `X-Forwarded-*`
  fields, built from the connection (the socket peer, or the client a trusted PROXY header named), the downstream
  scheme and the `Host`; inbound fields of those kinds survive only from a peer in `trusted_proxies`, and then
  only extended with this hop, never passed through as they arrived. An application behind the proxy can therefore
  read the last address of `X-Forwarded-For`, or the last `for=` of `Forwarded`, as the address this proxy saw.
  Spellings with `_` (`X_Forwarded_For`) are removed too. Other client-address fields (`X-Real-IP`,
  `True-Client-IP`, …) pass through and must not be trusted. On a PROXY LOCAL or UNKNOWN connection the client
  address is the load balancer's own, so a load balancer in `trusted_proxies` makes the client's fields trusted there. It forwards paths without normalizing them and refuses, with 400, a
  path with a `.` or `..` segment (also as `%2e`), an encoded slash, backslash or NUL, a raw backslash, a `%u`
  escape or escapes that are not UTF-8, so a request cannot leave its mount prefix on an upstream that normalizes.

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

- Keep certificate verification on. To trust a private CA, load it with `tls::load_verify_file` (that CA alone) or
  `trust_store::system_default()->with_roots_from_pem_file` (in addition to the system roots), or use a pin,
  instead of disabling verification.
- For mutual TLS, load only the CA that issues your clients. A server never uses the system roots unless its
  `trust` was built from them explicitly.
- Give every SOCKS5, CONNECT-UDP or CONNECT-IP server authentication or an `authorize` callback, and decide private,
  loopback and link-local destinations there.
- Enable PROXY protocol only behind a load balancer, with `trusted_sources` limited to it.
- Put only the addresses of proxies you operate in a reverse proxy's `trusted_proxies`; behind it, trust a
  forwarding field only as far as the last address your own proxies added.
- Enable 0-RTT only for idempotent routes, add an `accept_early_data` check when servers of one name do not share a ticket ring, and keep the 425 rule.
- Use `require_retry` on QUIC listeners exposed to spoofed traffic, and bound accepted connections in the
  application.
- Rotate `tls::ticket_keys` (`rotate()`) and keep their lifetime short; share one ring between workers that serve the
  same name.
- Keep `request_timeout`, `header_timeout`, `send_timeout` and the HTTP/2 and HTTP/3 abuse limits; give
  `http::app` listeners a `max_connections` that fits the host's memory and descriptors.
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
  Linux, macOS and Windows. See [CI](../contributing/ci.md#style-static-analysis-and-fuzzing). Not yet covered by a
  target of their own: reverse-proxy header handling, the DoH URI template and freshness rules, the SOCKS5 server
  state machine over a stream, the HTTP/3 client role, ECH ClientHello reconstruction, QUIC transport frame
  dispatch, `ticket_keys::open`, HTTP/1 `request_upgrade`, WebSocket over HTTP/2 and HTTP/3, and
  `parse_socket_address`.
- **Sanitizers.** The test suite runs under AddressSanitizer, UndefinedBehaviorSanitizer and LeakSanitizer in CI.
- **Interoperability.** curl, `openssl s_client`, h2spec in strict mode, h2load and nghttpx run against PACE in CI,
  and the QUIC interop runner's cases against independent implementations run on demand.
- **TLS conformance.** CI runs BoringSSL's BoGo runner against both roles of PACE TLS: the positive handshakes and
  the negative families (downgrade and version negotiation, unexpected and malformed messages, trailing data, client
  authentication, invalid signatures and key shares, renegotiation refusal, ECH decoding and outer extensions, PSK
  binders, resumption and 0-RTT). The runner checks the alert PACE sends. Cases that need a feature PACE omits on
  purpose (TLS 1.0 and 1.1, RSA key exchange, session-ID resumption, renegotiation) or where RFC 8446 lets PACE
  answer differently from BoringSSL are listed with their reasons in `tests/interop/bogo_config.json`. tlsfuzzer runs
  its TLS 1.3 conformance, fuzzed-record and invalid-message scripts, and TLS 1.3 post-handshake authentication,
  against the PACE server. See [CI](../contributing/ci.md#tls-conformance).
- **Static analysis.** clang-tidy runs over every source file; warnings fail the build.
- **Security reviews.** Before 1.0 the TLS state machine and the QUIC transport had independent reviews, summarized
  below. Defences against the attack classes above (request smuggling, HTTP/2 rapid reset and CONTINUATION floods,
  QUIC amplification, TLS downgrade, open relays) have regression tests; fixes for fuzz findings add the input to
  the seed corpus.

## Independent reviews (1.0)

Before 1.0.0, the TLS state machine and the QUIC transport each had an independent, read-only review of the source.
Every finding was fixed in 1.0 with a regression test, except two: OCSP soft-fail is now documented as policy, and one
QUIC finding turned out not to be a defect. The [changelog](https://github.com/TabNahida/PACE/blob/main/CHANGELOG.md)
lists every change.

| Review | Scope | Findings | Outcome |
|:--|:--|:--|:--|
| TLS state machine | The record layer, handshake framing, the TLS 1.3 and 1.2 client and server state machines, ECH, PSK and 0-RTT, certificate verification policy and compression, the QUIC-TLS boundary | 14: 5 low, 9 informational; no exploitable authentication, key-schedule or memory-safety defect | 13 fixed; OCSP soft-fail documented as policy |
| QUIC transport | Packet and frame parsing, connection setup and the accept queue, connection IDs, address validation, migration and multipath, stream and CRYPTO reassembly, key updates, qlog | 11: 3 high, 2 medium, 3 low, 3 informational | 10 fixed; one low finding is not a defect and a test pins the bound it suspected |

The high and medium QUIC findings were denial-of-service issues reachable by an unauthenticated or connected peer:

- **High:** Initials from unvalidated addresses could fill the accept queue and lock new clients out. Handshakes now
  run in the listener, only completed connections are queued, and a busy listener sends a Retry or refuses with
  CONNECTION_REFUSED.
- **High:** a chain of RETIRE_CONNECTION_ID frames made the endpoint issue new connection IDs without bound.
  Retiring an ID that was never sent is now a PROTOCOL_VIOLATION.
- **High:** each stale NEW_CONNECTION_ID frame queued another RETIRE_CONNECTION_ID. A retirement is now sent once,
  and more than 32 unacknowledged ones on a path close the connection.
- **Medium:** on a validated path, every PATH_CHALLENGE drew its own padded response outside congestion control.
  Only the last challenge in a packet is answered, within congestion control.
- **Medium:** out-of-order STREAM fragments were bounded per stream and charged to flow control only by their
  highest offset, so one-byte frames could hold about 84 MB of heap from about 7 MB of traffic. The bound is now
  per connection.

The low and informational findings were resource bounds (ClientHello size, CRYPTO reassembly before address
validation, Brotli decompression memory, runs of empty records and KeyUpdates, the 0-RTT replay record, qlog growth
from spoofed packets), work repeated per handshake or record (ECH decryption, certificate compression, rejected 0-RTT),
conformance to RFC 8446, RFC 9000 and RFC 9001 (alerts, PSK modes, error codes, small Initials, the AEAD limit), a
TLS 1.2 client that accepted a ServerKeyExchange scheme it had not offered, an ECH retry after HelloRetryRequest that
failed, and verification policy: pin and `verify_peer` modes skipped the leaf's validity period, and OCSP is
soft-fail.
