# TLS (`pace/tls.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

Enable `tls = true` to use PACE TLS 1.2 and 1.3 over TCP or any ordered [byte stream](../net/README.md#byte_stream).
QUIC and HTTP/3 also enable this module. The `crypto` config selects OpenSSL 3.5+ (default) or AWS-LC for
cryptographic primitives and X.509. PACE implements the record and handshake protocols and links only the provider's
crypto library. The optional named modules are `pace.tls` and `pace.crypto`.

## Configuration

Use `tls::config` for both TCP and QUIC, on clients and servers. A stream copies it when constructed. Identity,
trust roots, ticket keys and routed configurations have shared ownership. Finish configuring a copy before publishing
it to other threads. Callbacks can run concurrently on different reactors.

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
  `std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)`. `load_verify_file(config, path)` and
  `load_verify_pem(config, pem)` extend the configured store, including platform roots when `trust` is empty.
  The PEM input can be released after the call. Empty or mixed-content PEM throws `std::invalid_argument`.
- **Verification.** Set one of `certificate_pin`, `spki_pin` or `verify_peer` to replace CA verification.
  Pins are SHA-256 digests of the leaf certificate DER or its DER SubjectPublicKeyInfo;
  `crypto::spki_sha256(certificate)` computes the `spki_pin` value.
  `verify_peer` receives the peer-supplied DER chain, leaf first. Returning false or throwing rejects the peer.
  Pins and callbacks still check any supplied DNS name or IP address. To rely on one of these policies alone,
  pass an empty peer name. `insecure_skip_verify = true` disables certificate and name checks.
  Both providers require certificate signatures with at least 112 bits of security and keys of at least
  2048 bits for RSA, DSA and DH, or 224 bits for EC. The signature policy exempts trust anchor self-signatures
  and applies to server, client and OCSP responder chains.
- **OCSP.** Set `request_ocsp` to ask the server for a staple and validate it when received. With a pin
  or callback the server must send the leaf issuer with the chain if it staples a response. A revoked,
  stale or unauthenticated staple fails the handshake. OCSP requires peer verification.
- **Identity.** `use_certificate_chain(config, chain, key)` installs a leaf-first PEM chain and matching
  unencrypted private key. An unreadable file reports `std::system_error` with the operating system's code; invalid
  PEM blocks and mismatched keys throw `std::invalid_argument`. A failed load leaves the previous identity in place.
  You can supply `identity` directly, including credentials with an external signing callback.
  `select_identity` runs with the authenticated ECH inner ClientHello, or the ordinary ClientHello.
- **ALPN.** `alpn` lists protocols in preference order. A server selects its first match from the offered
  list. An empty list disables negotiation. If both lists are present and disjoint, the handshake fails.
  Each identifier is 1–255 bytes and the encoded list can occupy up to 65535 bytes.
- **Protocol.** Defaults negotiate TLS 1.2 or 1.3, with hybrid X25519MLKEM768 preferred in TLS 1.3. Set
  `hybrid = false` for classical groups. `version` can restrict TCP to one version. QUIC uses TLS 1.3.
  `record_size_limit` bounds incoming protected plaintext. The `certificate_compression` package config lists the
  TLS 1.3 certificate compression codecs to build, separated by commas, for example `"brotli,zlib"` or
  `"zlib,brotli,zstd"`. Clients offer all of them and decode any of them; servers compress with the first listed
  codec that the client offers.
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
anchors. PACE first verifies the chain against the roots added to the store, such as those from `load_verify_file`.
When none of them anchors the chain, PACE passes the chain to `SecTrustEvaluateWithError` with the SSL policy for
the peer name, with network fetching disabled so a handshake never waits for a revocation or intermediate
download. On the path the platform returns, PACE then checks the peer name, key and signature strength and any
stapled OCSP response, as it does for its own roots. `trust_store(trust_roots::none)` never consults the platform.

On **Android**, PACE reads `/apex/com.android.conscrypt/cacerts` (Android 14 and later) or
`/system/etc/security/cacerts` and drops the certificates in `/data/misc/user/<user>/cacerts-removed` (system CAs
disabled in Settings), where `<user>` is the Android user of the process. As Android does by default for
applications targeting API level 24 and later, CAs the user installed are not trusted. `SSL_CERT_FILE` and
`SSL_CERT_DIR` override this search. PACE does not read the application's Network Security Configuration; an
application that trusts user CAs adds them with `load_verify_file` or `with_roots`.

When no platform roots are found, the first use of the system store throws `std::system_error` with
`std::errc::no_such_file_or_directory`.

### Client certificates

Clients set `identity` for a fixed certificate or `select_client_identity` to choose per request.
The callback receives the server's DER CA distinguished names and wire signature scheme IDs, any separate
certificate signature schemes, and TLS 1.2 certificate types. The views are valid during the call.
When no compatible identity is chosen, the client sends an empty Certificate.

A server sets `request_client_certificate = true` to request a certificate and allow an empty Certificate.
Set `require_client_certificate = true` to require the client to present a certificate. Configure `trust`, a pin
or `verify_peer` to authenticate the chain. PACE also verifies the client's proof of private-key possession.
Both modes disable resumption tickets and perform client authentication in the initial handshake.
After the handshake, `peer_verified()` reports whether the client authenticated, and
`peer_certificates()` returns its chain on `stream`, `session` and `handshake13`.

### Server name routing (SNI)

```cpp
pace::tls::config domain;
pace::tls::use_certificate_chain(domain, "a-chain.pem", "a-key.pem");
domain.alpn = {"h2", "http/1.1"};
pace::tls::add_server_name(server, "a.example", domain);
server.unknown_sni = pace::tls::sni_policy::reject;
```

`add_server_name(config, name, target)` retains a snapshot of the target's settings. Exact ASCII DNS names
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

A stream server's `on_client_hello` runs on its reactor once, on the first wire ClientHello before writing any
TLS bytes. The `client_hello` contains borrowed views of the raw handshake frame, SNI, offered ALPN,
versions, cipher suites and key shares, in wire order. Binary fields (`raw_message`, `session_id` and each key
share's `key_exchange`) are `std::span<const std::byte>`; SNI and ALPN names are `std::string_view`.
`parse_client_hello(message)` parses a complete handshake frame given as a `std::span<const std::byte>`. A thrown
callback rejects the handshake.

| `client_hello_action` | Effect |
|:--|:--|
| `proceed()` | Apply the ordinary SNI policy |
| `select(config)` | Retain and use a snapshot of the selected configuration, bypassing the SNI table |
| `reject()` | Send a fatal handshake alert |
| `handoff()` | Pause for `handshake_with_handoff<Transport>()` without sending TLS bytes |

A handoff returns the original transport and a `std::vector<std::byte>` holding every byte already read, including
the constructor prefix. When continuing with a TLS handshake on another stream, pass those bytes as `pre_read`.
Use `inspect_client_hello` when borrowing a transport for inspection and routing it yourself.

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
  group that `hybrid = false` or `key_exchange_group` disables;
- no TLS 1.3 cipher suite, signature scheme or group is one PACE supports, or the template omits `tls13_cipher`;
- supported_versions omits TLS 1.3, or TLS 1.2 while `version` allows it; with TLS 1.2 allowed the template must
  also be able to negotiate it (extended_master_secret, renegotiation_info and a PACE TLS 1.2 suite and group);
- the configuration uses SNI, ALPN, `record_size_limit`, `request_ocsp` or `ech_configs` and the template has no
  slot for it, the record size limits differ, or the template's `alpn` entry lists protocols and `config.alpn` is
  empty;
- compress_certificate offers a codec that the build cannot decode, or psk_key_exchange_modes offers psk_ke (0)
  without psk_dhe_ke (1);
- pre_shared_key is not last, or the template lists cookie, QUIC transport parameters or ECH outer extensions;
- the configuration is for QUIC or `version = tls12`. QUIC ClientHellos follow RFC 9001 instead, without a session ID.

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

With ECH, the inner ClientHello offers only TLS 1.3, as in BoringSSL: TLS 1.2 cipher suites and versions,
extended_master_secret, renegotiation_info, ec_point_formats and session_ticket are left out. The outer ClientHello
follows the same template with the public name and the real ECH payload, so, unlike PACE's own outer ClientHello,
it carries the ALPN list as Chrome's does.

### Finalizing the ClientHello

`finalize_client_hello` runs on a TCP client for each ClientHello after its key shares exist and before the message
enters the transcript and goes on the wire, with or without a template. After a HelloRetryRequest it runs again
with the new key share. A QUIC configuration or one with `version = tls12` throws `std::invalid_argument` when the
client is created. The `client_hello_builder` is valid during the call:

```cpp
std::span<const std::byte, 32> random() const noexcept;
std::span<const std::byte> session_id() const noexcept;
std::span<std::byte, 32> mutable_random();         // not after a HelloRetryRequest
std::span<std::byte> mutable_session_id();         // not after a HelloRetryRequest
void resize_session_id(std::size_t size);          // at most 32 bytes; new bytes are zero; not after a retry
bool hello_retry() const noexcept;
std::vector<crypto::named_group> key_share_groups() const;
std::vector<std::byte> key_share(crypto::named_group group) const;
crypto::secret_buffer ephemeral_private_key(crypto::named_group group) const;
std::vector<std::byte> serialized_without_session_id() const;
```

Changes to the random and the session ID are part of the transcript and the sent message. RFC 8446 requires the
second ClientHello after a HelloRetryRequest to repeat the first one's random and session ID, so when
`hello_retry()` is true, `mutable_random`, `mutable_session_id` and `resize_session_id` throw `std::logic_error`;
a callback that changes them some other way fails the handshake with `internal_error`.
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
    if (hello.hello_retry()) {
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

## Stream

`tls::stream(io, config)` owns a new TCP socket. Await `connect(endpoint, peer_name)`. For an accepted or
already connected TCP socket, construct `tls::stream(std::move(socket), config)` and await `handshake()` on
the server. For an already connected client, pass `tls::role::client` to the constructor and the expected
peer name to `handshake(peer_name)`. Both `connect` and `handshake` accept an optional explicit SNI argument
separate from the verified name. `config.server_name` sets the default override. An empty override suppresses SNI.
An unmodified client sends its DNS peer name as SNI and omits SNI for a numeric IP address.

Use `selected_protocol()` to check ALPN, `server_name()` for SNI and `peer_certificates()` for the
peer's DER chain. `peer_verified()` reports whether the configured verification policy authenticated the
peer. `resumed()`, `early_data_accepted()` and `ech_accepted()` expose negotiated TLS status.
`set_no_delay()` and endpoint and PROXY protocol accessors require a TCP transport.

After the handshake, one `read_some` and one `write_all` can overlap on a full-duplex transport.
`shutdown_write()` sends `close_notify` and leaves the read direction open. A read into a nonempty buffer
returns zero after the peer's `close_notify`. Bare transport EOF throws `std::system_error` with
`std::errc::protocol_error`, as do protocol and certificate verification failures. Transport errors and
cancellation retain their own error codes. `shutdown(timeout)` and `close_gracefully(timeout)` exchange
`close_notify` and close. On timeout they close and return. `close()` cancels pending I/O and closes
immediately. Keep the stream alive and unmoved until pending operations finish.
`write_all` completes once all ciphertext for the call has been handed to the transport. The stream keeps no
outbound buffer.

### Custom transports

Pass any owned `byte_stream` to the stream constructor. Use `pre_read` (a `std::span<const std::byte>`, copied)
for TLS record bytes already consumed from that transport. An adapter that serializes I/O declares
`supports_concurrent_io() const noexcept` and returns false. A custom transport may provide
`shutdown(std::chrono::milliseconds)` for cleanup after the TLS shutdown. With a full-duplex transport,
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

## Functions

```cpp
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
task<stream> accept(tcp::stream transport, const config& configuration);
task<std::vector<std::byte>> async_exchange(tcp::endpoint peer, std::string expected_name,
                                            std::span<const std::byte> request, std::size_t reply_size,
                                            client_options options = {});
[[nodiscard]] std::vector<std::byte> exchange(tcp::endpoint peer, std::string expected_name,
                                              std::span<const std::byte> request, std::size_t reply_size,
                                              blocking_options wait = {}, client_options options = {});
```

`connect` verifies `expected_name` on the running context. Pass `{.tls = &configuration}` for custom settings.
`accept` owns the accepted transport and borrows the configuration through task completion. The two
exchange calls use one budget for TCP connect, TLS handshake, request, exact-length reply and shutdown: the
operation boundary the coroutine form runs in (`pace::with_deadline`), or the blocking form's `wait`, a 30-second
total budget by default. `max_reply_size` defaults to 1 MiB. On a listener with PROXY protocol,
`stream.remote_endpoint()` throws `std::logic_error` until the TCP transport's header has been read, as
[`tcp::stream::remote_endpoint()`](../net/tcp.md#proxy-protocol) does.

With the proxy module, pass `{.proxy = chain}` to the proxy-aware `connect` overload. Configure trust for
HTTPS proxy hops independently with `chain.trust`. [Proxy reference](../proxy/README.md)

## Errors and operation limits

Run operations on the transport's owning context. With TCP or a plain SOCKS5 tunnel, a read cancelled while
waiting for ciphertext can be retried without losing data. On other transports, TLS closes the stream if a
cancelled read may have consumed ciphertext. Cancelling a write closes the stream, since part of a TLS record
may already be on the wire.
Overlapping operations in one direction, using a moved-from stream, or reading or writing before the handshake
throws `std::logic_error`. Handshake and full shutdown require exclusive access.
`shutdown` and `close_gracefully` default to a 100 ms bound. Apply a deadline to bound a handshake.

TLS protocol errors, including a write after `shutdown_write`, close or fail the operation with
`std::system_error(std::errc::protocol_error)`. Invalid arguments such as a malformed SNI name, an invalid ALPN
list or an empty peer name with CA verification throw `std::invalid_argument`. An operation on a closed
transport throws `std::errc::bad_file_descriptor` in a `std::system_error`.
[Deadlines and cancellation](../runtime/structured-concurrency.md)

TLS 1.2 AES-GCM send keys allow at most ⌊2^24.5⌋ records, including the final `close_notify`.
At the limit, a stream sends the alert and fails application writes with
`std::system_error(std::errc::value_too_large)`. A caller using `session` directly sends the alert returned
by `take_pending_alert()`. TLS 1.3 sends a KeyUpdate before its AES-GCM key limit.
[RFC 9325 §4.4](https://www.rfc-editor.org/rfc/rfc9325.html#section-4.4)

## Resumption, early data and ECH

Share a `ticket_keys` instance across server connections in one resumption domain. Cache immutable client
tickets with `on_ticket` and pass the applicable ticket through `resume`. Both endpoints set
`max_early_data` for 0-RTT. A TLS server on a byte stream advertises and accepts early data only for
`http/1.1`. A stream transport with serialized I/O disables early data. QUIC applies its own application
policy. The server enforces ticket scope, age and single use, and may use `accept_early_data` to atomically
check a shared replay cache.

Resumption reuses an authenticated chain while the ticket, chain validity and OCSP freshness remain current
under the same name and verification policy. PACE reruns `verify_peer` on each connection. If the cached
certificate fails verification, the client drops the PSK and proceeds with a full handshake.

On a client, `try_early_handshake(peer_name, bytes)` reports whether it sent the entire buffer and the
server accepted it. The server gets accepted bytes separately with `take_early_data()`.
The HTTP/1 client overload `async_fetch(io, endpoint, config, peer_name, request, limits)` uses 0-RTT for
GET, HEAD and OPTIONS and retries a direct early request once at 1-RTT after 425. HTTP/1 and HTTP/3 servers
set `request.early_data` and reject other methods received early with 425. The reverse proxy forwards
`Early-Data: 1`. QUIC applications can use `connection::connect_early` for replay-safe data.

Supply a binary ECHConfigList in `ech_configs`. Shared-mode servers set `decryption_keys`. In split mode,
`serve_ech_frontend(client, keys, route)` forwards the decrypted ClientHelloInner to a backend chosen by
`route(ech_route)`. A HelloRetryRequest keeps the same ECH decryption context. If decryption fails,
the route sees the outer name and the original ClientHello. Enable `ech_backend` only on backends that
trust their frontend. The owned-config TCP `connect(io, config, endpoint, peer_name)` overload retries one
authenticated ECH configuration update on a fresh connection. Application-managed transports can handle
`ech_retry` to recover.

`tls::session` provides a sans-I/O record layer, and `handshake13` exposes handshake frames and traffic
secrets for transports such as QUIC. `session::receive_record(ciphertext)` processes at most one record and reports
the input it used in `session_output::consumed`. Input that does not complete a record is buffered and counted as
consumed. `application_record` reports whether the call completed an application-data record.
`session::detach()` returns a `detached_session` with the records the session would still send (`outbound`, for
example a requested KeyUpdate response, which a caller switching to raw bytes normally drops) and the buffered
ciphertext (`unread`). Afterwards every operation on the session throws `std::logic_error`. The protocol and peer checks are listed in the
[interop manifest](../../../tests/interop/peers.json). For a complete loopback example with test
certificates, see [TLS and DNS](../../tutorial/10-tls-and-dns.md).
