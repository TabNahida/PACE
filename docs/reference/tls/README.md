# TLS (`pace/tls.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

Enable `tls = true` to use PACE TLS 1.2 and 1.3 over TCP or any ordered [byte stream](../net/README.md#byte_stream).
QUIC and HTTP/3 also enable this module. The `crypto` config selects OpenSSL 3.5+ (default) or AWS-LC for
cryptographic primitives and X.509. PACE implements the record and handshake protocols and links only the provider's
crypto library. The optional named modules are `pace.tls` and `pace.crypto`.

| Header | Contents |
|:--|:--|
| `<pace/tls.hpp>` | Everything below |
| `<pace/tls/alert.hpp>` | `alert`, `alert_error` |
| `<pace/tls/handshake.hpp>` | `config`, `protocol_version`, `cipher_preference`, `client_authentication`, `sni_policy`, `negotiated_parameters`, `cipher_suite_name`, `use_certificate_chain`, `load_verify_file`, `load_verify_pem`, `add_server_name`, `handshake13`, `encryption_level`, `handshake_message` |
| `<pace/tls/stream.hpp>` | `stream`, `accept`, `connect`, `client_hello_handoff`, `detached_transport`, `inspect_client_hello` |
| `<pace/tls/session.hpp>` | `session`, `detached_session` |
| `<pace/tls/client_hello.hpp>` | `client_hello`, `client_hello_key_share`, `parse_client_hello` |
| `<pace/tls/fingerprint.hpp>` | `client_hello_template`, `client_hello_extension`, `extension_type`, `fingerprints` |
| `<pace/tls/server_hello.hpp>` | `server_hello_builder`, `flight_message`, `flight_record` |
| `<pace/tls/ticket.hpp>` | `session_ticket`, `ticket_keys` |
| `<pace/tls/ech.hpp>` | `ech_key`, `ech_config_list`, `ech_frontend`, `ech_retry_error` |
| `<pace/tls/ech_split.hpp>` | `serve_ech_frontend`, `ech_route` |

## Configuration

Use `tls::config` for both TCP and QUIC, on clients and servers. Streams, sessions and handshakes take it by value:
pass an rvalue to move it in. Identity, trust roots, ticket keys and routed configurations have shared ownership.
Finish configuring a copy before publishing it to other threads. Callbacks can run concurrently on different reactors.

```cpp
pace::tls::config server;
pace::tls::use_certificate_chain(server, "server-chain.pem", "server-key.pem");
server.alpn = {"http/1.1"};

pace::tls::config client;
pace::tls::load_verify_file(client, "private-ca.pem");
client.alpn = {"http/1.1"};
auto connection = co_await pace::tls::connect(endpoint, "api.example.com", {.tls = &client});
```

- **Trust.** Clients verify the chain and the expected DNS name or IP address. An empty `trust` uses the shared
  platform roots, loaded on first use; [Platform roots](#platform-roots) lists where they come from. To trust only
  application roots, initialize `trust` with
  `std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)`. `load_verify_file(config, path)`
  (a `std::filesystem::path`) and `load_verify_pem(config, pem)` extend the configured store. When `trust` is
  empty the result holds only the loaded certificates, not the platform roots, as with OpenSSL's
  `SSL_CTX_load_verify_locations`. To trust a private CA in addition to the platform roots, say so:
  `config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(path)`, or set `trust` to
  `system_default()` before loading. The PEM input can be released after the call. An unreadable file throws
  `std::system_error` with the operating system's code; an empty path and empty, invalid or mixed-content PEM throw
  `std::invalid_argument`.
- **Verification.** Set at most one of `certificate_pin`, `spki_pin`, `verify_peer` and `insecure_skip_verify`;
  none selects CA chain verification against `trust`. Setting two throws `std::invalid_argument` when the stream,
  session or handshake is created. Pins are SHA-256 digests of the leaf certificate DER or its DER
  SubjectPublicKeyInfo; `crypto::spki_sha256(certificate)` computes the `spki_pin` value.
  `verify_peer` receives the peer-supplied DER chain, leaf first. Returning false or throwing rejects the peer.
  Pins and callbacks still check any supplied DNS name or IP address, and the leaf certificate's validity period;
  `verify_validity_period = false` skips only the validity check (see
  [Accepting a REALITY-style server](#accepting-a-reality-style-server)).
  A name is matched against the certificate's subject alternative names only, never the subject's common name,
  and a wildcard stands for one whole leftmost label. A peer name that starts with a dot throws
  `std::invalid_argument` when the client is created, under every policy.
  To rely on one of these policies alone, pass an empty peer name and set `allow_empty_peer_name = true`; without
  it, an empty peer name throws `std::invalid_argument` as it does under CA verification.
  `insecure_skip_verify = true` disables certificate and name checks, and accepts an empty peer name too.
  [QUIC's `connect()`](../quic/README.md#connection_base) follows the same rules for an empty name.
  Both providers require certificate signatures with at least 112 bits of security and keys of at least
  2048 bits for RSA, DSA and DH, or 224 bits for EC. The signature policy exempts trust anchor self-signatures
  and applies to server, client and OCSP responder chains.
- **OCSP.** Set `request_ocsp` to ask the server for a staple and validate it when received. With a pin
  or callback the server must send the leaf issuer with the chain if it staples a response. A revoked,
  stale or unauthenticated staple fails the handshake. OCSP requires peer verification. Checking is soft-fail,
  as in browsers: a server that sends no staple is accepted, including a TLS 1.2 server that acknowledges
  `status_request` and then omits CertificateStatus (RFC 6066 §8), and the TLS Feature (must-staple) certificate
  extension is not enforced, so `request_ocsp` does not stop an attacker who holds a revoked certificate and its key
  from omitting the staple.
- **Identity.** `use_certificate_chain(config, chain, key)` installs a leaf-first PEM chain and matching
  unencrypted private key, both given as `std::filesystem::path`. An unreadable file reports `std::system_error`
  with the operating system's code; an empty path, invalid PEM blocks and mismatched keys throw
  `std::invalid_argument`. A failed load leaves the previous identity in place.
  You can supply `identity` directly, including credentials with an external signing callback.
  `select_identity` runs with the authenticated ECH inner ClientHello, or the ordinary ClientHello.
- **ALPN.** `alpn` lists protocols in preference order. A server selects its first match from the offered
  list. An empty list disables negotiation. If both lists are present and disjoint, the handshake fails.
  Each identifier is 1–255 bytes and the encoded list can occupy up to 65535 bytes.
- **Protocol.** Defaults negotiate TLS 1.2 or 1.3, with hybrid X25519MLKEM768 preferred in TLS 1.3. `groups` lists
  the key exchange groups in preference order; empty selects `x25519_mlkem768`, `x25519`, `p256` and `p384`. A client
  sends key shares for the X25519 groups listed, or for the first group when it lists neither. TLS 1.2 uses the listed
  groups it supports (`x25519`, `p256`, `p384`). For classical groups only, set
  `groups = {named_group::x25519, named_group::p256, named_group::p384}`. `tls13_ciphers` lists the TLS 1.3 cipher
  suites in preference order; empty selects `aes_128_gcm`, `aes_256_gcm` and `chacha20_poly1305`. A duplicate or
  unsupported entry in either list throws `std::invalid_argument` when the stream, session or handshake is created.
  `version` can restrict TCP to one version. QUIC uses TLS 1.3. A client that allows TLS 1.2 also offers
  `rsa_pkcs1_sha256` and `rsa_pkcs1_sha384` in signature_algorithms, as RFC 8446 permits for TLS 1.2 servers; a TLS
  1.2 ServerKeyExchange signed with a scheme the ClientHello did not offer fails with `illegal_parameter`, and TLS 1.3
  CertificateVerify never accepts PKCS #1. `record_size_limit` bounds incoming protected plaintext. A TLS 1.3 server packs consecutive
  encrypted handshake messages into one record when they fit the peer’s limit, unless `finalize_server_hello` lays
  them out. The `certificate_compression` package config lists the TLS 1.3 certificate compression codecs to
  build, separated by commas, for example `"brotli,zlib"` or `"zlib,brotli,zstd"`. Clients offer all of them and
  decode any of them; servers compress with the first listed codec that the client offers.
- **Cipher order.** A server defaults to `cipher_order = pace::tls::cipher_preference::server`. Set
  `server.cipher_order = pace::tls::cipher_preference::client` to choose the first acceptable suite in each
  ClientHello. This applies to TLS 1.2, TLS 1.3 and QUIC, using the selected virtual host's configuration.
  The server still enforces `tls13_ciphers` for TLS 1.3 and checks credentials, groups, signature schemes and
  ticket compatibility. The setting has no effect on clients.
- **Diagnostics.** `key_log` receives NSS-format lines without a trailing newline. These contain connection
  secrets. Exceptions from the callback are ignored.

### Platform roots

`crypto::trust_store::system_default()`, used when `trust` is empty, takes its roots from the platform:

| Platform | Roots |
|:--|:--|
| Linux, FreeBSD | `SSL_CERT_FILE` and `SSL_CERT_DIR` when set; otherwise the first distribution bundle found (for example `/etc/ssl/certs/ca-certificates.crt`), then the `/etc/ssl/certs` or `/etc/pki/tls/certs` directory |
| macOS | The system anchors with the admin and user trust settings applied: roots trusted there are added and distrusted anchors removed |
| Windows | The Windows ROOT certificate store |
| iOS | None are loaded; the platform evaluates the chain, as described below |
| Android | The system CA store without the certificates the user disabled, plus the CA certificates the user installed |

On **iOS** (and tvOS, visionOS and Mac Catalyst) the public Security framework API cannot list the system
anchors. PACE first verifies the chain against the roots added to the store, such as those from `with_roots_from_pem_file`.
When none of them anchors the chain, PACE passes the chain to `SecTrustEvaluateWithError` with the SSL policy for
the peer name, with network fetching disabled so a handshake never waits for a revocation or intermediate
download. On the path the platform returns, PACE then checks the peer name, key and signature strength and any
stapled OCSP response, as it does for its own roots. `trust_store(trust_roots::none)` never consults the platform.

On **Android**, PACE reads `/apex/com.android.conscrypt/cacerts` (Android 14 and later) or
`/system/etc/security/cacerts` and drops the certificates in `/data/misc/user/<user>/cacerts-removed` (system CAs
disabled in Settings), where `<user>` is the Android user of the process. As Android does by default for
applications targeting API level 24 and later, CAs the user installed are not trusted. `SSL_CERT_FILE` and
`SSL_CERT_DIR` override this search. PACE does not read the application's Network Security Configuration; an
application that trusts user CAs adds them to the system store with `with_roots` or `with_roots_from_pem_file`.

When no platform roots are found, the first use of the system store throws `std::system_error` with
`std::errc::no_such_file_or_directory`.

### Client certificates

Clients set `identity` for a fixed certificate or `select_client_identity` to choose per request.
The callback receives the server's DER CA distinguished names and wire signature scheme IDs, any separate
certificate signature schemes, and TLS 1.2 certificate types. The views are valid during the call.
When no compatible identity is chosen, the client sends an empty Certificate.

Servers can opt in to advertising DER-encoded CA distinguished names through `config::client_authorities`.
CertificateRequest carries them in order during TLS 1.2, TLS 1.3 and QUIC handshakes and in a later TLS 1.3
`request_client_certificate()`. The default list is empty. TLS 1.2 sends an empty list and TLS 1.3 omits the
`certificate_authorities` extension. List only issuers you are willing to disclose. The list guides client
certificate selection. It neither changes the server's verification policy nor draws names from the trust store.

`ca_pem` can contain multiple certificates. Use `subject_der` from the [certificate metadata](../crypto/README.md)
and compare each candidate certificate's `issuer_der` to `request.authorities` in `select_client_identity`.

```cpp
const auto authorities = pace::crypto::certificates_from_pem(ca_pem);
for (const auto& ca : authorities)
{
    server.client_authorities.push_back(pace::crypto::inspect_certificate(ca).subject_der);
}
```

Server setup checks both the default configuration and each SNI virtual host. Invalid DER names and oversized
lists throw `std::invalid_argument`. Each name adds a two-byte length. The complete list must fit in 65,535 bytes.
TLS 1.3 and automatic negotiation must also leave room for the signature algorithms and framing in the enclosing
extension list.

A server chooses with `client_auth`, a `tls::client_authentication`:

| `client_auth` | Effect |
|:--|:--|
| `none` (default) | Never ask for a certificate |
| `request` | Ask for a certificate and accept a client that sends an empty Certificate |
| `require` | Ask for a certificate and fail the handshake unless the client presents one |

Configure `trust`, a pin or `verify_peer` to authenticate the chain. A server never falls back to the system roots,
which would admit any certificate a public CA issued: with `request` or `require` and none of `trust`,
`certificate_pin`, `spki_pin`, `verify_peer` and `insecure_skip_verify`, creating the stream, session, handshake or
QUIC listener handshake throws `std::invalid_argument`, for the listener's configuration and for each virtual
host. Give `trust` a store that holds only the CAs that issue your clients: `load_verify_file(server, "client-ca.pem")`
on a configuration whose `trust` is empty does that, as does `trust_store(trust_roots::none)` with `add_root`.
PACE also verifies the client's proof of
private-key possession. `request` and `require` disable resumption tickets and perform client authentication in the
initial handshake.
After the handshake, `peer_verified()` reports whether the client authenticated, and
`peer_certificates()` returns its chain on `stream`, `session` and `handshake13`.

### Post-handshake client authentication

A TLS 1.3 server can ask for a client certificate after the handshake (RFC 8446 §4.6.2), for example only when a
request reaches a protected path. Both sides opt in with `config::post_handshake_auth = true`:

- **Client.** The ClientHello offers the `post_handshake_auth` extension. A CertificateRequest that arrives later is
  answered while the client reads, with `select_client_identity` or `identity` as during the handshake, or with an
  empty Certificate when neither yields a compatible certificate. A client that did not offer the extension fails
  on such a request with `unexpected_message`. A ClientHello template needs an empty
  `extension_type::post_handshake_auth` slot; creating the client throws `std::invalid_argument` without one. A
  template that lists the slot while the flag is off sends it as given, as in 1.0, and the client answers every
  request with an empty Certificate.
- **Server.** The server verifies the client's certificate under its verification policy (`trust`, a pin,
  `verify_peer` or `insecure_skip_verify`), which must be set as for `client_auth`; otherwise creating the server
  throws `std::invalid_argument`. Unlike `client_auth`, the flag does not ask during the handshake and leaves
  resumption tickets enabled. A resumed connection starts without a client certificate.

```cpp
pace::tls::config server;
pace::tls::use_certificate_chain(server, "server-chain.pem", "server-key.pem");
pace::tls::load_verify_file(server, "client-ca.pem");
server.post_handshake_auth = true;

pace::tls::stream secure(std::move(socket), server);
co_await secure.handshake();
// ... read a request that needs a client certificate ...
const bool authenticated = secure.post_handshake_auth_available() && co_await secure.request_client_certificate();
```

| Member | Effect |
|:--|:--|
| `stream::post_handshake_auth_available()`, `session::post_handshake_auth_available()` | Server only: true after a TLS 1.3 handshake whose client offered the extension, with `post_handshake_auth` set, a protocol other than `h2`, no request pending and no `close_notify` in either direction |
| `stream::request_client_certificate(policy = client_authentication::request)` | Sends a CertificateRequest and waits for the answer. Returns true when the client sent a certificate that the verification policy accepted, false when it declined. Under `insecure_skip_verify` any certificate is accepted and `peer_verified()` stays false |
| `session::request_client_certificate(policy = client_authentication::request)` | The CertificateRequest records to send; keep calling `receive` until `client_certificate_pending()` is false |
| `session::client_certificate_pending()` | Whether a request still awaits the client's Finished |

Afterwards `peer_certificates()` and `peer_verified()` describe the latest answer: a later declined request clears
an earlier certificate. A certificate that fails verification fails the connection with `bad_certificate`; with
`client_authentication::require`, so does an answer without a certificate, with `certificate_required`. Both throw
`std::system_error(std::errc::protocol_error)` after sending the alert. `client_authentication::none` throws
`std::invalid_argument`, and a call while the exchange is unavailable throws `std::logic_error`.

`stream::request_client_certificate` takes the read direction, so no other read may be pending; a write may overlap.
Application records that the client sends before its answer, up to 1 MiB, stay readable afterwards: `read_some`
returns their bytes and `read_record()` returns them record by record. `detach()` throws `std::logic_error` until
they are read, as it does for any decrypted plaintext. More than 1 MiB fails the call with `protocol_error`. Failure and cancellation close the stream. A client may take as long as it likes to
answer, so bound the wait with a deadline or cancellation.

Post-handshake authentication is TLS 1.3 over TCP only. QUIC ignores the flag (RFC 9001 §4.4 forbids the
exchange) and TLS 1.2 has no such message. HTTP/2 forbids it (RFC 8740): a server never offers it on an `h2`
connection and a client that negotiated `h2` fails with `unexpected_message` on a post-handshake CertificateRequest.
The HTTP servers of PACE own their streams and do not expose this exchange; use it on a `tls::stream` or
`tls::session` the application drives.

### Server name routing (SNI)

```cpp
pace::tls::config domain;
pace::tls::use_certificate_chain(domain, "a-chain.pem", "a-key.pem");
domain.alpn = {"h2", "http/1.1"};
pace::tls::add_server_name(server, "a.example", domain);
server.unknown_sni = pace::tls::sni_policy::reject;
```

`add_server_name(config, name, target)` retains a snapshot of the target's settings. It is the only way to fill
`server_names`: it normalizes the keys (lower case, `*.` for a wildcard), and a server rejects a table with any other
key with `std::invalid_argument`. Exact ASCII DNS names
win over wildcard suffixes. A wildcard such as `*.example.com` requires at least one preceding label.
The longest matching suffix wins. Matching ignores ASCII case and one trailing dot. Invalid DNS names,
IP addresses, duplicates, self-registration and targets with their own SNI table throw
`std::invalid_argument`. Missing and unknown names independently use `missing_sni` and `unknown_sni`.
Both default to `use_default`; `reject` fails the handshake. A matched virtual host supplies its own
credentials, ALPN and authentication policy. A TCP server selects the virtual host before negotiating its
TLS version. TLS 1.2 stapling uses the selected host's OCSP response. On a shared-mode ECH listener SNI routing
uses the decrypted inner name.
The listener sets the wire parameters required before choosing a host, including the record size limit.

### ClientHello callback

`tls::config::on_client_hello` applies only to TCP. QUIC servers ignore this callback without reporting an error.

A TCP server's `on_client_hello` runs on its reactor once, on the first wire ClientHello before writing any
TLS bytes. The `client_hello` contains borrowed views of the raw handshake frame, SNI, offered ALPN,
versions, cipher suites and key shares, in wire order. Binary fields (`raw_message`, `session_id` and each key
share's `key_exchange`) are `std::span<const std::byte>`; SNI and ALPN names are `std::string_view`.
`parse_client_hello(message)` parses a complete handshake frame, including its four-byte header, given as a
`std::span<const std::byte>`; the returned views borrow `message`. The bytes come from a peer, so a malformed
ClientHello throws `std::system_error(std::errc::protocol_error)`. A thrown callback rejects the handshake.

| `client_hello_action` | Effect |
|:--|:--|
| `proceed()` | Apply the ordinary SNI policy |
| `select(config)` | Retain and use a snapshot of the selected configuration, bypassing the SNI table |
| `reject()` | Send a fatal handshake alert |
| `handoff()` | Pause for `handshake_with_handoff<Transport>()` without sending TLS bytes |

A handoff returns the original transport and a `std::vector<std::byte>` holding every byte already read, including
the constructor prefix. When continuing with a TLS handshake on another stream, pass those bytes as `pre_read`.

Use `inspect_client_hello` when borrowing a transport for inspection and routing it yourself:

```cpp
template <class Transport>
task<inspected_hello> inspect_client_hello(Transport& transport, std::span<const std::byte> pre_read = {});

struct inspected_hello
{
    std::vector<std::byte> records; // every byte read, in wire order: the ClientHello records and anything after them
    std::vector<std::byte> message; // the ClientHello handshake message with its four-byte header
    [[nodiscard]] client_hello hello() const; // parse_client_hello(message)
};
```

It reads the first ClientHello from a borrowed transport whose `read_some` returns `task<std::size_t>`, and stops
before writing any TLS bytes. `pre_read` holds bytes already read from the transport; it is copied before the task
is returned. Hand the transport and `records` to the selected backend, or replay `records` as `pre_read` through a
TLS stream on this endpoint. Keep the `inspected_hello` alive and unmoved while using the views from `hello()`.
A malformed record or ClientHello, or end of stream before it completes, throws
`std::system_error(std::errc::protocol_error)`.

### Browser ClientHello fingerprints

A TCP client can send the ClientHello of a mainstream browser instead of PACE's own, so that the handshake looks
like that browser on the wire. Set `fingerprint` to a template from `tls::fingerprints` (`<pace/tls/fingerprint.hpp>`):

```cpp
pace::tls::config client;
client.fingerprint = pace::tls::fingerprints::chrome_155();
client.alpn = {"h2", "http/1.1"}; // what the browser offers; list the protocols the application speaks
auto connection = co_await pace::tls::connect(endpoint, "www.example.com", {.tls = &client});
```

| Preset | JA4 | Notes |
|:--|:--|:--|
| `chrome_155()` | `t13d1517h2_8daaf6152771_cb7bf5808d99` | ML-DSA and GREASE signature schemes, ALPS 0x44cd, trust anchor IDs |
| `chrome_133()` | `t13d1516h2_8daaf6152771_d8a2da3f94cd` | ALPS 0x44cd |
| `chrome_131()` | `t13d1516h2_8daaf6152771_02713d6af862` | ALPS 0x4469 |
| `firefox_148()` | `t13d1715h2_5b57614c22b0_a54fffd0eb61` | See below |
| `safari_26_3()` | `t13d2013h2_a09f3c656075_7f0f34a4126d` | |
| `safari_16_0()` | `t13d2014h2_a09f3c656075_14788d8d241b` | No hybrid group, TLS 1.0 and 1.1 in supported_versions |
| `ios_14()` | `t13d2613h2_2802a3db6c62_845d286b0d67` | From 2020; current iOS is closer to `safari_26_3()` |
| `edge_106()` | `t13d1516h2_8daaf6152771_e5627efa2ab1` | Current Edge is Chromium and sends Chrome's ClientHello |

The Chrome presets permute their extensions on each connection, as Chrome does, and send X25519MLKEM768 and X25519
shares and a GREASE ECH extension. `firefox_148()` sends no GREASE, reuses the X25519 component of its hybrid share
as its X25519 share and also sends a P-256 share. Following its source, it sends neither session_ticket nor
psk_key_exchange_modes (Firefox 120 sent both), so a client using it never offers a TLS 1.3 PSK or a TLS 1.2
ticket, even with `resume` set. `chrome()`, `edge()`, `firefox()` and
`safari()` return the newest preset of each browser (`edge()` returns `chrome_155()`) and can change between PACE
releases; use a versioned name to keep a fingerprint fixed. The preset data are taken from
[uTLS](https://github.com/refraction-networking/utls) (BSD-3-Clause) at commit 360383f8, and the JA4 values above
are what PACE sends.

A client must decode every certificate compression algorithm it offers. The Chrome presets and `edge_106()` offer
Brotli, the Safari presets zlib and `firefox_148()` zlib, Brotli and zstd; `ios_14()` offers none. Creating a client
with a template that offers a codec the build lacks throws `std::invalid_argument` naming the
`certificate_compression` package config. To use every preset, build with all three codecs:

```lua
add_requires("pace", {configs = {tls = true, certificate_compression = "zlib,brotli,zstd"}})
```

Each connection gets fresh random values. GREASE follows BoringSSL: one value for cipher suites, one for groups
(shared by supported_groups and key_share), one for signature schemes and one for versions, and two GREASE
extensions with different values. The session ID has 32 random bytes. The padding extension, when listed, pads a
ClientHello of 256 to 511 bytes, counting its four-byte header, to 512 bytes. A HelloRetryRequest keeps the
random, session ID, GREASE values and extension order, drops the GREASE key share and the padding and adds the
cookie after key_share.

A template lists cipher suites and extensions in wire order. Lists may contain `tls::grease` where a GREASE value
goes. What an extension carries depends on its `type`:

| `type` | Content |
|:--|:--|
| `server_name`, `extended_master_secret`, `renegotiation_info`, `ec_point_formats`, `status_request`, `signed_certificate_timestamp`, `session_ticket`, `padding`, `encrypted_client_hello`, `early_data`, `pre_shared_key` | Written by PACE; leave the fields empty |
| `post_handshake_auth` | `data`, sent as given; it must be empty when `config.post_handshake_auth` is set, and without the flag the client declines every request |
| `supported_groups`, `signature_algorithms`, `signature_algorithms_cert`, `delegated_credentials`, `supported_versions`, `psk_key_exchange_modes`, `compress_certificate` | `values` in wire order |
| `key_share` | `values`: the groups that get a key share; `grease` adds a one-byte GREASE share |
| `record_size_limit` | `record_size_limit`: the limit, or 0 to use `config.record_size_limit` |
| `alpn` | `protocols`: the browser's list, for reference; PACE sends `config.alpn` |
| `application_settings`, `application_settings_old` | `protocols` for ALPS, sent for those also offered in ALPN; `data`: the client's settings |
| `grease` | `data`: the extension body. At most two |
| Any other code point | `data`, sent unchanged |

PACE writes SNI from the peer name, the key shares, the ECH extension (real ECH when `ech_configs` is set,
otherwise GREASE ECH with the template's AEAD IDs and payload lengths), and `pre_shared_key` and `early_data` when
resuming, at their positions or at the end. `shuffle_extensions` permutes all other extensions except GREASE,
padding and pre_shared_key; `share_hybrid_x25519` selects the Firefox key share.

The ALPN extension carries `config.alpn`, in its order. The presets' browsers offer `h2, http/1.1`; a template whose
`alpn` entry lists protocols requires a non-empty `config.alpn`, so that an application never offers a protocol it
does not speak by accident. A template's record size limit is used when `config.record_size_limit` is 0 and must
match it otherwise. Creating the client session or `handshake13` checks the template against the configuration and
throws `std::invalid_argument` when:

- supported_groups, signature_algorithms, supported_versions or key_share is missing, or an extension is listed
  twice, or more than two GREASE extensions are listed;
- a key share names a group outside supported_groups or one PACE does not implement, or the template offers a
  group PACE implements that a non-empty `groups` leaves out;
- no TLS 1.3 cipher suite, signature scheme or group is one PACE supports, or the template offers none of a
  non-empty `tls13_ciphers`;
- supported_versions omits TLS 1.3, or TLS 1.2 while `version` allows it; with TLS 1.2 allowed the template must
  also be able to negotiate it (extended_master_secret, renegotiation_info and a PACE TLS 1.2 suite and group);
- the configuration uses SNI, ALPN, `record_size_limit`, `request_ocsp` or `ech_configs` and the template has no
  slot for it, the record size limits differ, or the template's `alpn` entry lists protocols and `config.alpn` is
  empty;
- compress_certificate offers a codec that the build cannot decode, or psk_key_exchange_modes offers psk_ke (0)
  without psk_dhe_ke (1);
- pre_shared_key is not last, or the template lists cookie, QUIC transport parameters or ECH outer extensions;
- the client is a QUIC client (`handshake13::client` with transport parameters) or the configuration sets
  `version = tls12`. QUIC ClientHellos follow RFC 9001 instead, without a session ID.

Templates may offer cipher suites, groups, signature schemes and versions that PACE cannot negotiate, as browsers
do. A server that selects one (a cipher suite in its ServerHello, a group in a HelloRetryRequest, a signature scheme)
fails the handshake with `handshake_failure`; a value the client did not offer, or a TLS 1.2 cipher suite in a TLS
1.3 ServerHello, fails with `illegal_parameter`. A server's answers to extensions PACE does not use are ignored where TLS allows: OCSP staples
unless `request_ocsp` is set, certificate timestamps and TLS 1.2 session tickets without `on_ticket`. In
EncryptedExtensions and in each CertificateEntry, the client also ignores answers to the other extensions it sent
but does not interpret, such as `trust_anchors`; an extension it did not send fails with `unsupported_extension`.
When a server negotiates ALPS, the client answers with the entry's `data` in its own EncryptedExtensions, as Chrome
does; the server's settings are not exposed.

A client that offers delegated_credentials verifies a server's delegated credential as RFC 9345 requires: the leaf
certificate must carry the DelegationUsage extension and the digitalSignature key usage, the leaf key's signature
over the credential must verify with a scheme from signature_algorithms, the credential must not have expired and
must expire within 7 days, counted from the certificate's notBefore, and its `dc_cert_verify_algorithm` must be one
the client offered. CertificateVerify must then use that scheme and verify with the credential's public key. An
invalid credential fails with `illegal_parameter`, and a credential the client did not ask for with
`unexpected_message`. PACE servers do not issue delegated credentials.

A server's CompressedCertificate must use an algorithm the client offered (`illegal_parameter` otherwise, and
`unexpected_message` without compress_certificate), and one that does not decompress fails with `bad_certificate`.
Decompression memory is bounded by the declared length: a Brotli stream whose declared window or tables need more
than about twice that length plus 3 MiB also fails with `bad_certificate`.

With ECH, the inner ClientHello offers only TLS 1.3, as in BoringSSL: TLS 1.2 cipher suites and versions,
extended_master_secret, renegotiation_info, ec_point_formats and session_ticket are left out. The outer ClientHello
follows the same template with the public name and the real ECH payload, so, unlike PACE's own outer ClientHello,
it carries the ALPN list as Chrome's does.

### Finalizing the ClientHello

`finalize_client_hello` runs on a TCP client for each ClientHello after its key shares exist and before the message
enters the transcript and goes on the wire, with or without a template. After a HelloRetryRequest it runs again
with the new key share. A QUIC client or a configuration with `version = tls12` throws `std::invalid_argument` when
the client is created. The `client_hello_builder` is valid during the call:

```cpp
[[nodiscard]] std::span<const std::byte, 32> random() const noexcept;
[[nodiscard]] std::span<const std::byte> session_id() const noexcept;
[[nodiscard]] std::span<std::byte, 32> mutable_random();    // not after a HelloRetryRequest
[[nodiscard]] std::span<std::byte> mutable_session_id();    // not after a HelloRetryRequest
void resize_session_id(std::size_t size);                   // at most 32 bytes; new bytes are zero; not after a retry
[[nodiscard]] bool hello_retried() const noexcept;
[[nodiscard]] std::vector<crypto::named_group> key_share_groups() const;
[[nodiscard]] std::vector<std::byte> key_share(crypto::named_group named_group) const;
[[nodiscard]] crypto::secret_buffer ephemeral_private_key(crypto::named_group named_group) const;
[[nodiscard]] std::vector<std::byte> serialized_without_session_id() const;
```

Changes to the random and the session ID are part of the transcript and the sent message. `resize_session_id`
throws `std::invalid_argument` above 32 bytes. RFC 8446 requires the second ClientHello after a HelloRetryRequest
to repeat the first one's random and session ID, so when `hello_retried()` is true, `mutable_random`,
`mutable_session_id` and `resize_session_id` throw `std::logic_error`; a callback that changes them some other way
fails the handshake with `internal_error`.
`ephemeral_private_key` returns the X25519 private key (for X25519MLKEM768, its X25519 component) or the
big-endian P-256 or P-384 scalar of an offered share, in a buffer that is wiped on release. `key_share` and
`ephemeral_private_key` throw `std::invalid_argument` for a group without a share in this ClientHello; after a
HelloRetryRequest only the requested group has one.
`serialized_without_session_id` returns the complete handshake message with its four-byte header, as it will be
sent, with the session ID bytes zeroed. PSK binders are computed after the callback, so they are zero in it. An
exception from the callback fails the handshake.

With ECH the callback receives the inner ClientHello. Its session ID is also the outer ClientHello's
(RFC 9849), and a server's `select_identity` receives the same inner ClientHello. The outer ClientHello cannot be
authenticated this way, because its ECH payload already authenticates the session ID.

A REALITY-style client hides a token in the session ID, sealed under a key derived from its X25519 share and the
server's static key, with the ClientHello as associated data:

```cpp
client.fingerprint = pace::tls::fingerprints::chrome();
client.alpn = {"h2", "http/1.1"};
client.finalize_client_hello = [server_public](pace::tls::client_hello_builder& hello) {
    using namespace pace::crypto;
    if (hello.hello_retried()) {
        return; // the token stays bound to the first ClientHello, whose session ID is repeated
    }
    const auto info = pace::as_bytes("REALITY");
    auto own = hello.ephemeral_private_key(named_group::x25519);
    auto shared = x25519_shared(std::span<const std::byte, 32>(own.data(), 32), server_public);
    auto key = hkdf_expand(hash::sha256, hkdf_extract(hash::sha256, hello.random().first(20), shared), info, 32);
    hello.resize_session_id(32);
    auto aad = hello.serialized_without_session_id();
    std::vector<std::byte> packet = token_bytes(); // 16 bytes, followed by room for the tag
    packet.resize(32);
    aead(cipher::aes_256_gcm, direction::encrypt, key).seal(hello.random().last<12>(), aad, packet);
    std::ranges::copy(packet, hello.mutable_session_id().begin());
};
```

The server's `select_identity` receives the raw ClientHello: it finds the X25519 key share with
`parse_client_hello`, derives the same key with its static private key, zeroes the session ID and opens the token,
returning null to reject the handshake. After a HelloRetryRequest the second ClientHello repeats the session ID but
carries a new key share, so a server must check the token against the first ClientHello. `select_identity` sees the
ClientHello the server answers, which is the second one after a retry; a PACE server that checks tokens should
therefore accept a group that the client's first ClientHello shares, such as X25519. A template whose first
ClientHello has no X25519 share can use the X25519 component of its X25519MLKEM768 share, which
`ephemeral_private_key(named_group::x25519_mlkem768)` returns.

### Finalizing the ServerHello

> **Warning: these hooks break RFC 8446 on purpose.** They exist so that a server can look like another one on the
> wire, as a REALITY (XTLS) server does: it answers an authenticated client with a borrowed site's ServerHello, signs
> CertificateVerify with a scheme the client did not offer and pads its records to the site's sizes. Ordinary
> clients may reject such a handshake, and a mistake here weakens or breaks interoperability. A configuration
> without `finalize_server_hello`, or a hook that changes nothing, sends the same bytes and runs the same checks as
> without it.

`finalize_server_hello` runs on a TCP server for each TLS 1.3 ServerHello, after the ClientHello is processed and
the credentials are chosen (`select_identity` included), and before the ServerHello enters the transcript and goes
on the wire. It is not called for a HelloRetryRequest; after one, it runs for the ServerHello that answers the
second ClientHello. A TLS 1.2 handshake never calls it: set `version = protocol_version::tls13` to refuse TLS 1.2
clients. The hook of the configuration that answers the handshake runs, so a virtual host or a configuration that
`on_client_hello` selects can set its own for each connection. A QUIC server with the hook throws
`std::invalid_argument` when it is created. An exception from the hook fails the handshake with `internal_error`.
The `server_hello_builder` (`<pace/tls/server_hello.hpp>`) is valid during the call; each member that throws
`std::invalid_argument` leaves it unchanged, so the hook may catch the error and go on:

```cpp
struct flight_message
{
    std::uint8_t type = 0;  // 8 EncryptedExtensions, 13 CertificateRequest, 11 Certificate,
                            // 25 CompressedCertificate, 15 CertificateVerify, 20 Finished
    std::size_t size = 0;   // with the 4-byte header; for CertificateVerify the largest it can be
};

struct flight_record
{
    std::size_t messages = 1;  // consecutive flight messages in this record, at least one
    std::size_t wire_size = 0; // the record's size on the wire, header included; 0 sends it unpadded
};

class server_hello_builder
{
public:
    static constexpr std::size_t record_overhead = 22; // header, inner content type and AEAD tag
    [[nodiscard]] std::span<const std::byte> message() const noexcept;
    [[nodiscard]] bool hello_retried() const noexcept;
    [[nodiscard]] bool resumed() const noexcept;
    [[nodiscard]] std::size_t max_record_size() const noexcept;
    [[nodiscard]] std::vector<flight_message> flight() const;
    void use_template(std::span<const std::byte> server_hello);
    void force_signature_scheme(crypto::signature_scheme scheme);
    void set_flight_layout(std::vector<flight_record> layout);
    void add_padding_records(std::vector<std::size_t> after_finished, std::vector<std::size_t> after_client_finished);
};
```

- **The ServerHello.** `message()` is the ServerHello handshake message, with its four-byte header, as it will be
  sent. `use_template(server_hello)` replaces it with a complete ServerHello message, typically the borrowed site's
  answer to this very ClientHello. PACE keeps the template's random, legacy_session_id, cipher suite and extension
  order, writes its own key share into the template's key_share extension, and puts the result in the transcript.
  The template must select TLS 1.3 (legacy_version 0x0303 and supported_versions 0x0304) and the null compression
  method, echo the client's legacy_session_id, select a cipher suite that this server's `tls13_ciphers` allows and
  the client offered, and a group that this server's `groups` allows and for which the client sent a key share,
  with a key_exchange as long as this server's share for that group (32 bytes for X25519, 1120 for
  X25519MLKEM768, 65 for P-256, 97 for P-384). Its only extensions may be supported_versions, key_share and, exactly
  when `resumed()`, pre_shared_key selecting identity 0; anything else, a duplicate extension, the
  HelloRetryRequest random or a malformed message throws `std::invalid_argument`. When the template selects
  another group or cipher suite than PACE chose, PACE answers the client's share for that group and uses that
  suite and its hash. After a HelloRetryRequest the group and the suite must stay the retry's, and with a PSK the
  suite must stay the one the PSK was accepted for. When the server accepted ECH, the last eight bytes of the
  random still carry the ECH acceptance confirmation (RFC 9849), written after the hook returns. The template's
  random is sent as it is, so use the site's answer to this ClientHello, never a fixed template that would repeat
  one server random on every connection.
- **The CertificateVerify scheme.** `force_signature_scheme(scheme)` signs CertificateVerify with `scheme` even if
  the client's signature_algorithms lacks it. The scheme must be one TLS 1.3 CertificateVerify uses (Ed25519,
  ECDSA P-256 or P-384, RSA-PSS) and one the credentials support, or it throws `std::invalid_argument`. With the
  hook set, a client that offers no scheme the credentials support is refused only if the hook does not force one;
  that refusal then comes after the key exchange and the hook, so a client whose key share is also invalid fails
  with `illegal_parameter` instead of `handshake_failure`. A client that sends no signature_algorithms at all is
  refused before the hook, as RFC 8446 requires. A resumed handshake sends no CertificateVerify, so the call then
  has no effect.
- **The record layout.** `flight()` lists the encrypted first flight in order: EncryptedExtensions, then for a full
  handshake any CertificateRequest, the Certificate (or CompressedCertificate) and CertificateVerify, and Finished.
  Sizes are exact except for CertificateVerify, which is the largest its signature can be: an ECDSA signature
  varies by a few bytes, and padding absorbs the difference. Finished follows the current cipher suite's hash, so
  read `flight()` after `use_template`. `set_flight_layout(records)` sends the flight in these records: each
  carries the next `messages` whole messages, padded with TLS 1.3 record padding to `wire_size` bytes on the
  wire, or unpadded when `wire_size` is 0. A record carrying messages of total size `n` needs at least
  `n + record_overhead` bytes; `max_record_size()` is the largest record the client accepts, its record_size_limit
  plus 21 (16406 without one). A record without messages, a message count other than the flight's, a size above
  `max_record_size()` or messages that do not fit throw `std::invalid_argument`; so a certificate chain larger than
  one record cannot be laid out. The layout is checked again when the hook returns, and a template or scheme set
  after it that no longer fits fails the handshake. An empty layout restores PACE's packing.
- **Padding records.** `add_padding_records(after_finished, after_client_finished)` sends empty application_data
  records padded to the given wire sizes, each from `record_overhead` to `max_record_size()`: the first list right
  after the record with the server's Finished, under the server's application keys, and the second once the
  client's Finished is processed, after any NewSessionTicket. Clients see empty application records, which PACE
  and other stacks skip (PACE accepts up to 32 in a row). A later call replaces both lists.

The rest of the handshake is unchanged. Session tickets, 0-RTT, client certificates (the CertificateRequest is part
of the flight), post-handshake authentication, KeyUpdate and alerts work as without the hook. A borrowed site never
accepts this server's PSK, so a template from one fails a resumed handshake: REALITY-style servers leave `tickets`
unset. A server that keeps tickets and lets templates choose the cipher suite issues tickets for the template's
suite; PACE accepts such a ticket only when its own preference picks the same suite for the next ClientHello.

A REALITY-style server authenticates the client in `on_client_hello` (for example from the session ID token that
[finalize_client_hello](#finalizing-the-clienthello) sealed), forwards the ClientHello to the borrowed site, and
selects a configuration that answers with the site's ServerHello and record sizes:

```cpp
server.on_client_hello = [&](const pace::tls::client_hello& hello) {
    if (!authenticated(hello)) {
        return pace::tls::client_hello_action::handoff(); // relay the connection to the site
    }
    auto site = ask_site(hello.raw_message); // the site's ServerHello and the sizes of its encrypted records
    pace::tls::config selected;
    selected.identity = reality_identity;     // Ed25519, notBefore = notAfter = 0001-01-01
    selected.finalize_server_hello = [site](pace::tls::server_hello_builder& builder) {
        builder.use_template(site.server_hello);
        builder.force_signature_scheme(pace::crypto::signature_scheme::ed25519);
        if (site.records.size() == 1) {
            builder.set_flight_layout({{builder.flight().size(), site.records[0]}}); // the site coalesced its flight
        } else {
            std::vector<pace::tls::flight_record> layout;
            for (auto size : site.records) {
                layout.push_back({1, size});
            }
            builder.set_flight_layout(std::move(layout));
        }
        builder.add_padding_records(site.ticket_records, {});
    };
    return pace::tls::client_hello_action::select(selected);
};
```

### Accepting a REALITY-style server

Two client options accept what such a server sends, without `insecure_skip_verify`:

- `unoffered_signature_schemes` lists TLS 1.3 CertificateVerify schemes accepted from the server although the
  ClientHello did not offer them, such as `{crypto::signature_scheme::ed25519}` when a browser template that lacks
  Ed25519 meets a REALITY server. Go's crypto/tls and uTLS accept such a scheme anyway; PACE requires this opt-in.
  The signature is still verified with the certificate's key, and a delegated credential still dictates its scheme.
  A scheme TLS 1.3 CertificateVerify cannot use (PKCS #1) throws `std::invalid_argument` when the client is
  created, whatever its `version`. TLS 1.2 ignores the list.
- `verify_validity_period = false` lets a pin or `verify_peer` accept certificates outside their validity period,
  such as a REALITY certificate whose notBefore and notAfter are both 0001-01-01. Only that check is skipped:
  names, key and signature strength, the pin or callback, OCSP staples (including the validity of the staple's
  issuer, with `request_ocsp`) and the CertificateVerify signature are still checked, and resumption is then not bounded by the certificates' validity (a ticket verified this way is
  not reused by a configuration that checks validity). CA chain verification always checks validity, so
  `false` without a pin, `verify_peer` or `insecure_skip_verify` throws `std::invalid_argument` when a client is
  created, or a server that verifies client certificates. The option applies the same way to a server verifying
  client certificates with a pin or `verify_peer`.

```cpp
pace::tls::config client;
client.fingerprint = pace::tls::fingerprints::chrome();
client.alpn = {"h2", "http/1.1"};
client.server_name = "www.example.com";        // the borrowed site's name
client.allow_empty_peer_name = true;
client.verify_peer = verify_reality_certificate; // checks the certificate against the shared key
client.verify_validity_period = false;
client.unoffered_signature_schemes = {pace::crypto::signature_scheme::ed25519};
```

## Stream

`tls::stream(io, config)` owns a new TCP socket. Await `connect(endpoint, peer_name)`. For an accepted or
already connected TCP socket, construct `tls::stream(std::move(socket), config)` and await `handshake()` on
the server. For an already connected client, pass `tls::role::client` to the constructor and the expected
peer name to `handshake(peer_name)`. Every constructor takes the configuration by value; pass an rvalue to move it
in. To send an SNI other than the verified name, set `config.server_name`; an empty string suppresses SNI. Without
it, a client sends its DNS peer name as SNI and omits SNI for a numeric IP address.

Use `selected_protocol()` to check ALPN, `server_name()` for SNI and `peer_certificates()` for the
peer's DER chain. [QUIC connections](../quic/README.md#connection_base) also expose `server_name()` and
return the inner name after ECH acceptance. `peer_verified()` reports whether the configured verification policy authenticated the
peer. `resumed()`, `early_data_accepted()` and `ech_accepted()` expose negotiated TLS status.
`set_no_delay()` and endpoint and PROXY protocol accessors require a TCP transport.

After the handshake, one `read_some` and one `write_all` can overlap on a full-duplex transport.
`shutdown_write()` sends `close_notify` and leaves the read direction open. A read into a nonempty buffer
returns zero after the peer's `close_notify`. Bare transport EOF throws `std::system_error` with
`std::errc::protocol_error`, as do protocol and certificate verification failures. Transport errors and
cancellation retain their own error codes. `close_gracefully(linger)` exchanges `close_notify` and closes.
When the linger expires it closes and returns; a zero linger sends `close_notify` without
waiting, and a negative one throws `std::invalid_argument`. `close()` cancels pending I/O and closes
immediately. Keep the stream alive and unmoved until pending operations finish.
`write_all` completes once all ciphertext for the call has been handed to the transport. Over TCP, a large TLS 1.3
write groups records into bounded batches. Each record respects the negotiated size limit and has its own
authentication tag. After a full receive, a large TCP read can fetch up to four maximum-size records once the
transport is ready. A parked read retains at most one record of transport scratch. Completed writes return their
ciphertext storage for reuse on the worker. When a read supplies one complete TLS 1.3 record, the stream can decrypt it in the receive buffer.
The HTTP/1.1 server can parse a complete request head there, and HTTP/2 can consume authenticated input directly.

### Negotiated parameters

Since 1.5.0, `stream`, `session` and `handshake13` expose
`std::optional<tls::negotiated_parameters> negotiated() const noexcept`. It returns an empty optional
before a successful handshake and on a moved-from object. A normal `close_notify` exchange or
`stream::close()` keeps the result available. The returned value owns its fields.
The [QUIC connection](../quic/README.md) exposes the same result through `quic::connection_base::negotiated()`.

| Field | Meaning |
|:--|:--|
| `version` | The negotiated `protocol_version::tls12` or `protocol_version::tls13`, even with automatic version selection. |
| `cipher_suite` | The IANA `std::uint16_t` number. For example, `tls::cipher_suite_name(0xc02b)` returns `"TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256"`. Unknown numbers yield an empty `std::string_view`. |
| `group` | The selected `crypto::named_group`, including any change after a HelloRetryRequest. TLS 1.2 resumption skips key exchange and leaves this empty. TLS 1.3 resumption still reports a group. |
| `peer_signature` | The `crypto::signature_scheme` used by the peer to sign the initial handshake. Empty on resumption and on a server when the client sends no certificate. Post-handshake client authentication leaves this value unchanged. |

Use `peer_verified()` to check whether the configured policy authenticated the peer.

### Custom transports

Pass any owned `byte_stream` to the stream constructor. Use `pre_read` (a `std::span<const std::byte>`, copied)
for TLS record bytes already consumed from that transport. An adapter that serializes I/O declares
`supports_concurrent_io() const noexcept` and returns false. A custom transport may provide
`close_gracefully(std::chrono::milliseconds)` for cleanup after the TLS close; it receives the linger left. With a full-duplex transport,
`pace::relay` carries both directions and forwards TLS half-closes.

### Leaving TLS at a record boundary

Some proxy protocols, such as XTLS Vision, exchange TLS records until a switch command and then copy raw bytes
over the same connection. `read_record()` returns the plaintext of the next application-data record, or
`std::nullopt` after a verified `close_notify`. It processes handshake records such as KeyUpdate and
NewSessionTicket on the way and leaves the ciphertext after that record unprocessed, even when the same transport
read returned it. `read_some` may decrypt every record it has read, so use `read_record()` from the point where
the peer may switch, and do not overlap the two. `read_record()` and `detach()` throw `std::logic_error` while
plaintext decrypted for `read_some` is still unread.

`detach<Transport>()` requires a completed handshake and no other operation. It writes nothing: no `close_notify`,
and no response to a KeyUpdate the peer requested, because that response is only owed before another application
record and a peer that has switched would read it as raw bytes. It returns a
`detached_transport<Transport>` with the original transport and `unread`: every byte read from the transport that
TLS has not processed, in wire order. Use `unread` before reading the transport again. The stream is then
moved-from. `Transport` defaults to `tcp::stream` and must match the type passed at construction.

```cpp
co_await pace::write(secure, switch_command); // on the transport when write_all completes
std::optional<std::vector<std::byte>> record;
while ((record = co_await secure.read_record()) && !is_switch(*record))
{
    handle(*record);
}
auto [socket, unread] = co_await secure.detach();
```

### Leaving TLS one direction at a time

XTLS Vision switches each direction on its own: the reader goes raw after the peer's "direct" command at the end of
a record, while the writer may still send one more encrypted record before it, too, writes raw. On a server the read
side usually switches first. A TLS 1.3 stream over TCP or a custom transport does this with four calls:

```cpp
task<std::vector<std::byte>> leave_read();
task<std::size_t> read_raw(std::span<std::byte> buffer);
task<void> leave_write();
task<void> write_raw(std::span<const std::byte> data);
```

`leave_read()` requires a completed handshake, no other read and no decrypted plaintext still unread. As for
`detach()`, read with `read_record()` from the point where the peer may switch. It writes nothing and returns every
byte read from the transport that TLS has not processed, in wire order: the start of the peer's raw bytes. Use them
before `read_raw()`, which reads the transport as its own `read_some` does and returns 0 at end of stream. As for
TLS reads ([Errors and operation limits](#errors-and-operation-limits)), a `read_raw()` cancelled while it waits for
input on TCP or a plain SOCKS5 tunnel can be retried without losing data; any other failure closes the stream.

`leave_write()` requires a completed handshake, no other write and no `close_notify` sent. It writes nothing, and
`write_raw()` then writes every byte straight to the transport, after any record a read already queued. After it
the stream never sends a TLS record again: `shutdown_write()` half-closes the transport (TCP FIN) instead of
sending `close_notify`, after which `write_raw()` throws `std::system_error(std::errc::broken_pipe)`.

Until it is left, a direction works as before, also while the other one carries raw bytes. On TCP or another
transport that supports concurrent I/O, one read and one write can still overlap, and either switch can happen while
the other direction has an operation in flight; on a transport with serialized I/O a switch, like any operation,
throws `std::logic_error` while the other direction is busy. A KeyUpdate
the peer requested is answered before the next encrypted record, as usual. Once the write side has left, no answer
is sent: it is only owed before another application record, so a requested KeyUpdate that arrives later is
processed without one, and one owed at `leave_write()` is dropped. A post-handshake CertificateRequest that arrives
after `leave_write()` cannot be answered and fails the read with `std::errc::protocol_error`, without an alert.
After `leave_read()` the peer's KeyUpdate, NewSessionTicket or `close_notify` would be raw bytes: the caller's
protocol must switch where the peer does. `request_client_certificate()` needs both directions in TLS.

TLS reads after `leave_read()` and TLS writes after `leave_write()` throw `std::logic_error`, as do raw I/O before
the switch, a second switch, or a switch while an operation in that direction is pending. TLS 1.2 throws
`std::system_error(std::errc::operation_not_supported)` and leaves the stream usable; QUIC streams do not apply.
`close()` sends no `close_notify` either. After either switch, `close_gracefully(linger)` sends `close_notify` only
if the write side still encrypts, waits for no `close_notify` from the peer, and closes the transport gracefully
within the linger: a TCP transport as `tcp::stream::close_gracefully` does (FIN, then discard input until EOF), a
custom one through its own `close_gracefully`. When `shutdown_write()` already sent the FIN, it discards input until
EOF the same way on either transport, so that closing with unread input does not reset the connection and lose bytes
still queued for the peer. `detach()` also works after either switch; after `leave_read()` its
`unread` is empty.

```cpp
// Server: the client's "direct" command ends the record that switches its upload.
std::optional<std::vector<std::byte>> record;
while ((record = co_await secure.read_record()) && !ends_with_direct(*record))
{
    forward(*record);
}
auto raw = co_await secure.leave_read();   // the client's first raw bytes
// ...later, the last encrypted record of the download, then raw bytes.
co_await secure.write_all(direct_block);
co_await secure.leave_write();
co_await secure.write_raw(payload);
```

PACE does not export the record state instead (cipher suite, traffic secrets and sequence numbers): continuing the
record layer outside the stream would put secrets in the caller's hands and duplicate its KeyUpdate, padding and
alert handling, while the two switches above keep the keys inside PACE.

## Functions

```cpp
task<stream> connect(io_context& io, config configuration, tcp::endpoint endpoint, std::string peer_name);
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
task<stream> accept(tcp::stream transport, config configuration);
task<std::vector<std::byte>> async_exchange(tcp::endpoint peer, std::string expected_name,
                                            std::span<const std::byte> request, std::size_t reply_size,
                                            client_options options = {});
[[nodiscard]] std::vector<std::byte> exchange(tcp::endpoint peer, std::string expected_name,
                                              std::span<const std::byte> request, std::size_t reply_size,
                                              blocking_options wait = {}, client_options options = {});
```

The first `connect` owns its configuration. The second verifies `expected_name` on the running context; pass
`{.tls = &configuration}` for custom settings, which must outlive the task, and null uses system trust. When the
server rejects ECH and authenticates retry configurations, both overloads retry once on a fresh connection with
them, without resumption or early data. `accept` owns the accepted transport and its configuration, so the task
can be stored or spawned. `async_exchange` copies `request` before returning. The two exchange calls use one
budget for TCP connect, TLS handshake, request, exact-length reply and shutdown: the operation boundary the
coroutine form runs in (`pace::with_deadline`), or the blocking form's `wait`, a 30-second total budget by default.
`max_reply_size` defaults to 1 MiB. On a listener with PROXY protocol, `stream.remote_endpoint()` throws
`std::logic_error` until the TCP transport's header has been read, as
[`tcp::stream::remote_endpoint()`](../net/tcp.md#proxy-protocol) does.

With the proxy module, pass `{.proxy = chain}` to the proxy-aware `connect` overload. Configure trust for
HTTPS proxy hops independently with `chain.trust`. [Proxy reference](../proxy/README.md)

## Errors and operation limits

`tls::session` and `tls::stream` throw `tls::alert_error` for alert failures during the handshake or while
processing subsequent records. It derives from `std::system_error` and keeps `std::errc::protocol_error`.
Catch the derived type first for details. `description()` returns a
[TLS alert number](https://www.iana.org/assignments/tls-parameters/tls-parameters.xhtml#tls-parameters-6)
as `tls::alert`. Even unknown values retain the original byte, available through
`static_cast<std::uint8_t>(error.description())`. A true `from_peer()` means the peer sent this alert.
Treat it as a diagnostic hint because the peer may still be unauthenticated. A local certificate rejection
reports `alert::bad_certificate` with `from_peer() == false`. A TLS 1.3 client may first see
`alert::certificate_required` on a read after completing its own handshake.

With `session`, drain `take_pending_alert()` once after a failure and send any nonempty records in order.
A peer's fatal alert produces no reply. A normal `close_notify` still ends reads. Transport EOF without an
alert remains a truncation error and does not throw `alert_error`. Authenticated ECH retry configurations
still have their own `ech_retry_error`.

Run operations on the transport's owning context. With TCP or a plain SOCKS5 tunnel, a read cancelled while
waiting for ciphertext can be retried without losing data. On other transports, TLS closes the stream if a
cancelled read may have consumed ciphertext. Cancelling a write closes the stream, since part of a TLS record
may already be on the wire.
Overlapping operations in one direction, using a moved-from stream, or reading or writing before the handshake
throws `std::logic_error`. Handshake and full shutdown require exclusive access.
`close_gracefully` defaults to a 100 ms bound. Apply a deadline to bound a handshake.

TLS protocol errors, including a write after `shutdown_write`, close or fail the operation with
`std::system_error(std::errc::protocol_error)`. So does a malformed ClientHello given to `parse_client_hello`,
`inspect_client_hello` or `serve_ech_frontend`, because those bytes come from a peer. A rejected ECH offer with
authenticated retry configurations throws `tls::ech_retry_error`, a `std::system_error` with the same code
([ECH](#ech)). Invalid arguments such as a malformed SNI name, an invalid ALPN list or an empty peer name with CA
verification throw `std::invalid_argument`. An operation on a closed transport throws
`std::errc::bad_file_descriptor` in a `std::system_error`.
[Deadlines and cancellation](../runtime/structured-concurrency.md)

TLS 1.2 AES-GCM send keys allow at most ⌊2^24.5⌋ records, including the final `close_notify`.
At the limit, a stream sends the alert and fails application writes with
`std::system_error(std::errc::value_too_large)`. A caller using `session` directly sends the alert returned
by `take_pending_alert()`. TLS 1.3 sends a KeyUpdate before its AES-GCM key limit.
[RFC 9325 §4.4](https://www.rfc-editor.org/rfc/rfc9325.html#section-4.4)

As in BoringSSL and OpenSSL, a peer fails with `unexpected_message` when it sends more than 32 empty records or
compatibility ChangeCipherSpec records in a row, or more than 32 KeyUpdates with no application data between them
(a KeyUpdate that answers a requested update starts a new count).

## Resumption, early data and ECH

Share a `ticket_keys` instance across server connections in one resumption domain. Cache client tickets with
`on_ticket` and pass the applicable ticket through `resume`. Both endpoints set `max_early_data` for 0-RTT. A TLS
server on a byte stream advertises and accepts early data only for `http/1.1`. A stream transport with serialized
I/O disables early data. QUIC applies its own application policy. The server enforces ticket scope, age and single
use, and may use `accept_early_data` to atomically check a replay store outside the ring. Single use combines the ±10 s ticket
age check with a record of recently used tickets (RFC 8446 §8.2–8.3): a ticket is remembered only until a replay of
its ClientHello would fail the age check, at most 20 s, so a client may present the same ticket's early data again
after that. The record holds up to 65,536 tickets; while it is full the server refuses early data, which costs only
the 0-RTT round trip.

`accept_early_data` is called after the ring accepted the early data, with the SHA-256 of the ticket (32 bytes,
borrowed for the call) and a `std::chrono::system_clock::time_point`: the wall-clock end of that replay window, at
most 20 s away, not the ticket's expiry. Record the digest until that time, atomically, and return true; return
false when it is already recorded, or cannot be, and the handshake continues without early data. An exception
fails the handshake.

```cpp
server.accept_early_data = [&store](std::span<const std::byte> ticket_digest,
                                    std::chrono::system_clock::time_point replay_until) {
    return store.insert_if_absent(ticket_digest, replay_until); // one atomic operation
};
```

Resumption reuses an authenticated chain while the ticket, chain validity and OCSP freshness remain current
under the same name and verification policy. PACE reruns `verify_peer` on each connection. If the cached
certificate fails verification, the client drops the PSK and proceeds with a full handshake. With
`verify_validity_period = false`, chain validity does not limit resumption.

On a client, the stream's `handshake_with_early_data(peer_name, bytes)` offers the whole buffer as 0-RTT when a
ticket permits it and reports whether it sent the entire buffer and the server accepted it; on false, send the
buffer after the handshake. The buffer is borrowed until the task completes. The server gets accepted bytes
separately with `take_early_data()`.
The HTTP/1 client call `http1::async_fetch(io, config, endpoint, peer_name, request)` uses 0-RTT for GET, HEAD
and OPTIONS when `config.max_early_data` is nonzero, and retries a direct early request once at 1-RTT after 425. HTTP/1 and HTTP/3 servers
set `request.early_data` and reject other methods received early with 425. The reverse proxy forwards
`Early-Data: 1`. QUIC applications can use `connection::connect_early` for replay-safe data.

### Session tickets

A client receives each ticket through `on_ticket` as a `std::shared_ptr<const session_ticket>` and offers one again
through `resume`. The ticket is opaque: only PACE's handshake reads its contents. Copies are independent, and every
copy wipes its secret when it is destroyed. A moved-from ticket may only be destroyed or assigned to; its accessors
then return empty values. The accessors help pick the ticket for a connection:

| `session_ticket` member | Returns |
|:--|:--|
| `peer_name()` | The name the server was authenticated for when the ticket was received |
| `alpn()` | The ALPN protocol of the connection that received the ticket, or an empty `std::string_view` |
| `lifetime()` | The lifetime the server granted, in `std::chrono::seconds`, counted from when the ticket was received |
| `max_early_data()` | The largest early data the server accepts with this ticket; 0 when it accepts none |

A server seals and opens tickets with a `ticket_keys` ring, set through `config::tickets`. It is not copyable and is
safe to use from several threads. Each generation reuses its AES-GCM contexts for sealing and opening tickets.
`ticket_keys(ttl)` sets the ticket lifetime, one hour by default; it must be
positive and at most seven days, otherwise the constructor throws `std::invalid_argument`. `rotate()` starts a new
key, and tickets sealed with the previous key still open until the next rotation. `lifetime()` returns the `ttl`
given at construction. The lifetime counts from the full handshake that started a chain of resumptions: a ticket
issued on a resumed connection lives only for what remains of it, advertises that remainder in whole seconds, and is
not issued when less than a second remains (a TLS 1.2 server then promises none), so resuming again and again does
not put off the next full handshake (RFC 8446 section 4.6.1).
The ring starts a new key by itself once the current one is a lifetime old, so with the
previous key every ticket opens for its whole lifetime; a key is also replaced after 2^36 tickets, which keeps
AES-GCM within its confidentiality bound and which no ring reaches below 110,000 tickets per second sustained for
seven days. The ring also remembers each ticket whose early data it accepted for as long as a replay of that
ClientHello could pass the ticket age check, at most 20 s, and refuses the ticket's early data until then: a
ClientHello's early data is accepted once per ring, and the same ticket carries early data again only in a new
ClientHello after that window.

```cpp
server.tickets = std::make_shared<pace::tls::ticket_keys>(std::chrono::hours(12));

client.on_ticket = [&cache](std::shared_ptr<const pace::tls::session_ticket> ticket) {
    cache.store(std::string(ticket->peer_name()), std::move(ticket)); // may run on any reactor
};
client.resume = cache.find("api.example.com");
```

### ECH

Supply a binary ECHConfigList in `ech_configs`. Shared-mode servers set `decryption_keys`. When the server rejects
ECH and sends retry configurations authenticated under its public name, the client handshake throws
`tls::ech_retry_error`. It derives from `std::system_error`, its code is `std::errc::protocol_error`, and
`retry_configs()` returns the server's ECHConfigList. Both `tls::connect` overloads catch it and retry once on a
fresh connection with `retry_configs()` as `ech_configs`, without resumption or early data. An application that
manages its own transport does the same: retry once with the new configurations.

In split mode, `serve_ech_frontend(client, keys, route, options, hello_timeout)` decrypts the ClientHello on `client`, forwards the
ClientHelloInner to a backend chosen by `route`, and then relays both directions unchanged with `options`, returning
the `relay_result`. The frontend never terminates TLS. `Route` must be invocable with `const ech_route&`; it is
called once and returns a task or other awaitable yielding a connected byte stream. `ech_route::server_name` is the
inner name after a successful decryption and the outer name otherwise, and `ech_route::ech_accepted` reports
whether the backend receives ClientHelloInner. If decryption fails, the backend sees the original ClientHello; a
backend that serves the public name there lets the client receive retry configurations. A HelloRetryRequest keeps
the same ECH decryption context. The ClientHello exchange, including the route call, is bounded by `hello_timeout`, a
`std::chrono::milliseconds` that defaults to 5 seconds, as a server policy against slow clients; when it runs out
the call throws `std::system_error(std::errc::timed_out)`, and a value that is not positive throws
`std::invalid_argument`. The enclosing boundary's deadline and cancellation apply too. A malformed
ClientHello or backend reply throws `std::system_error(std::errc::protocol_error)`. Both streams belong to the
running context. Enable `ech_backend` only on backends that trust their frontend, for connections from it.

### Server ECH keys

```cpp
std::array<std::byte, 32> private_key = load_x25519_private_key();
auto key = std::make_shared<const pace::tls::ech_key>(1, "public.example", 0, private_key);
pace::tls::ech_keys keys{key};
server.decryption_keys = keys;                         // shared mode
auto published = pace::tls::ech_config_list(keys);     // the ech parameter of the HTTPS DNS record
```

| Name | Purpose |
|:--|:--|
| `ech_key(id, public_name, maximum_name_length, private_key)` | A new X25519 ECHConfig with config ID `id`, outer SNI `public_name` (a DNS name the client-facing server can authenticate) and the RFC 9849 padding hint `maximum_name_length` (0 lets clients choose). It offers HKDF-SHA256 with AES-128-GCM and ChaCha20-Poly1305. An invalid public name or private key throws `std::invalid_argument` |
| `ech_key(encoded, private_key)` | Imports a provisioned ECHConfig exactly as distributed, validating its X25519 public key. A configuration whose public key does not match `private_key` throws `std::invalid_argument` |
| `ech_key::encoded()` | The serialized ECHConfig, valid while the key lives |
| `ech_keys` | `std::vector<std::shared_ptr<const ech_key>>`, the keys a server or frontend decrypts with. The first key's configuration is the one retry configurations advertise |
| `ech_config_list(keys)` | The ECHConfigList of `keys`, in order, as published in DNS |
| `ech_frontend(keys)` | The client-facing half of split-mode ECH for one connection, for a frontend that relays on its own. Retain it until the HelloRetryRequest exchange is complete, since the second ClientHello is decrypted with the same HPKE context |
| `ech_frontend::open(client_hello)` | The complete ClientHelloInner handshake message, or `std::nullopt` when the ClientHello offers no ECH that one of the keys decrypts. A malformed ECH extension throws `std::system_error(std::errc::protocol_error)` |

An `ech_key` is neither copyable nor movable; share it through `ech_keys`.

## Sans-I/O session and handshake

`tls::session` provides a sans-I/O record layer, and `handshake13` exposes handshake frames and traffic
secrets for transports such as QUIC. Both take the configuration by value. Their factories:

```cpp
class session
{
public:
    [[nodiscard]] static session client(config configuration, std::string peer_name);
    [[nodiscard]] static session server(config configuration);
    // ...
};

class handshake13
{
public:
    using transport_parameters_callback = std::function<std::vector<std::byte>(std::span<const std::byte>)>;

    // TLS 1.3 over TCP.
    [[nodiscard]] static handshake13 client(config configuration, std::string peer_name);
    [[nodiscard]] static handshake13 server(config configuration);
    // QUIC.
    [[nodiscard]] static handshake13 client(config configuration, std::string peer_name,
                                            std::vector<std::byte> quic_parameters);
    [[nodiscard]] static handshake13 server(config configuration, std::vector<std::byte> quic_parameters,
                                            transport_parameters_callback negotiate = {},
                                            std::function<std::vector<std::byte>()> issued_ticket_parameters = {});
    // ...
};
```

A QUIC client sends `quic_parameters` (opaque to TLS, possibly empty) as its quic_transport_parameters extension.
On a QUIC server, `quic_parameters` scope its tickets and are sent unless `negotiate` is set, in which case
`negotiate` receives the client's parameters and returns the server's. A compatible QUIC version change can change
the scope of newly issued tickets after PSK selection; `issued_ticket_parameters`, when set, returns it.
`received_quic_parameters()` and `peer_quic_parameters()` report the peer's parameters; treat them as provisional
until Finished.

Every output of `session` and `handshake13` is `[[nodiscard]]`. Send every returned record buffer in order:
dropping one desynchronizes the connection. `selected_protocol()` returns the negotiated ALPN protocol, or an empty
view, as on `stream`. `hello_retried()` reports whether the handshake went through a HelloRetryRequest.
`session::write_early` beyond `early_write_capacity()` throws `std::invalid_argument`. Views returned by accessors
stay valid until the object is next modified, moved or destroyed. A moved-from `session` or `handshake13` may only be
destroyed or assigned to; a moved-from session's const accessors report "not connected" and empty values.

`session::receive_record(ciphertext)` processes at most one record and reports the input it used in
`session_output::consumed`. Input that does not complete a record is buffered and counted as
consumed. `application_record` reports whether the call completed an application-data record.
`session::detach()` returns a `detached_session` with the records the session would still send (`outbound`, for
example a requested KeyUpdate response, which a caller switching to raw bytes normally drops) and the buffered
ciphertext (`unread`). Afterwards every operation on the session throws `std::logic_error`.
`post_handshake_auth_available()`, `request_client_certificate(policy)` and `client_certificate_pending()` drive
[post-handshake client authentication](#post-handshake-client-authentication) on a server session. The protocol and peer checks are listed in the
[interop manifest](../../../tests/interop/peers.json). For a complete loopback example with test
certificates, see [TLS and DNS](../../tutorial/10-tls-and-dns.md).
