# Crypto

[简体中文](README.zh.md) · [Reference](../README.md)

`<pace/crypto.hpp>` exposes synchronous cryptographic primitives in `pace::crypto`. Enable `tls = true` in the
`pace` package to use the module. QUIC, HTTP/3 and the experimental `--webrtc=y` source build also enable it. `crypto = "openssl"` (OpenSSL 3.5),
`crypto = "openssl4"` (OpenSSL 4.0) and `crypto = "aws-lc"` provide the same API. With named modules, use `import pace.crypto;`.

| Header | Contents |
|:--|:--|
| `<pace/crypto.hpp>` | Everything below |
| `<pace/crypto/primitives.hpp>` | `secret_buffer`, `erase`, `constant_time_equal`, `random_bytes`, hashes, MACs, KDFs, AEADs, AES modes, QUIC header protection, `legacy` |
| `<pace/crypto/key_exchange.hpp>` | `key_exchange`, `named_group`, `exchange_result`, `ike_key_exchange`, `ike_group`, `x25519_public`, `x25519_shared` |
| `<pace/crypto/hpke.hpp>` | `hpke` |
| `<pace/crypto/certificates.hpp>` | `credentials`, `trust_store`, `trust_roots`, `certificate_chain`, `certificates_from_pem`, `matches_identity`, `spki_sha256`, `verify_signature`, `signature_scheme` |
| `<pace/crypto/ed25519.hpp>` | `ed25519_public`, `ed25519_sign`, `ed25519_verify` |
| `<pace/crypto/mldsa.hpp>` | `mldsa65_public`, `mldsa65_sign`, `mldsa65_verify`, `mldsa_signing`, `supports_mldsa65_signing` |

`crypto::provider_access`, which the headers also declare, is implementation support for the TLS and QUIC modules
and not part of the API.

## Providers

The `crypto` package config (`--crypto=` in a source build) chooses the library behind the default primitives, X.509
operations and PACE TLS handshakes. xmake fetches the pinned version the first time a build needs it.

| `crypto` | Library | Choose it when |
|:--|:--|:--|
| `"openssl"` (default) | OpenSSL 3.5.7, a long-term support release | You have no reason to pick another |
| `"openssl4"` | OpenSSL 4.0.3 | Your application already links OpenSSL 4 and PACE must use the same libcrypto. CI tests it on Linux and macOS only; the build refuses it on Windows ARM64 |
| `"aws-lc"` | AWS-LC 5.12.0 | Handshake CPU matters: in the [comparisons](../../performance/comparisons.md), a connection with a full TLS 1.3 handshake (X25519, ECDSA certificate) cost the server 298 µs of CPU on AWS-LC against 417 µs on OpenSSL. BLAKE2s then comes from the [vendored](#vendored-code) reference code |

## Types and ownership

Binary data is `std::byte`, as in the rest of PACE. Inputs are `std::span<const std::byte>` (fixed-size keys,
nonces and seeds are `std::span<const std::byte, N>`), and results are `std::vector<std::byte>` or
`std::array<std::byte, N>` for packets, digests and other ordinary byte storage. Pass text, such as a label or a
password, through `pace::as_bytes("text")` from `<pace/net/buffer.hpp>`. `secret_buffer` owns HMAC results, HKDF
and PBKDF2 output, BLAKE3-derived keys, TLS PRF output, HPKE exports and shared secrets from the TLS, IKE and
X25519 key exchanges. It holds `std::byte` and provides `data()`, `size()`, `empty()` and iteration. Pass it
directly to a `std::span<const std::byte>` parameter or use `std::span(secret)` for writable access to a mutable
buffer.

`resize(size)`, `clear()`, `assign(bytes)` and copy assignment wipe any discarded bytes in
retained storage. Growth exposes zero-initialized bytes. Destruction and reallocation wipe the
entire allocation before release. A `secret_buffer` is copyable, and each copy is wiped the same way when it goes
away. `secret_buffer`'s `==` takes time that depends only on the two lengths, not on the contents, so comparing a
computed MAC or key against a received one does not leak where they differ. `secret_allocator<T>` is the allocator
behind that wiping; use it for a container of your own that holds secrets
(`std::vector<std::byte, secret_allocator<std::byte>>`).

| Function | Effect |
|:--|:--|
| `void erase(std::span<std::byte> data) noexcept` | Overwrites `data` with zeros in a way the compiler does not remove; the size is unchanged. Use it for keys in ordinary storage |
| `bool constant_time_equal(std::span<const std::byte> left, std::span<const std::byte> right) noexcept` | Compares the contents in time that depends only on the lengths; unequal lengths compare unequal. Use it for any secret comparison, such as a received tag |
| `void random_bytes(std::span<std::byte> output)` | Fills `output` with cryptographic randomness from the provider; a provider failure throws `std::runtime_error` |

Constructors read or copy keys during the call; no PACE object borrows a key or message after the call returns.

Use a separate context for each concurrent operation; one object is not safe to use from two threads at once,
while different objects are independent. Every context type (`hash_context`, `hmac_context`, `aead`,
`xchacha20_poly1305`, `aes_block`, `aes_cbc`, `legacy::aes_cfb128`, `header_protection`, `key_exchange`,
`ike_key_exchange`, `hpke`) is move-only. A moved-from context may only be destroyed or assigned to; any other call
throws `std::logic_error`. `hash_context` and `hmac_context` accept any number of `update(bytes)` calls, including
empty input. `finish()` returns the result and consumes the context. A provider update failure also consumes it.
`hash_context::finish(output)` instead writes the digest to `output`, which must hold exactly the digest size
(`std::invalid_argument` otherwise), and restarts the context for the next message, and `reset()` discards the input
so far: one context then hashes message after message, a packet transform's per-datagram hash for example, without
allocating a result or a new state. `digest(hash, message, output)` is the one-shot form; it computes BLAKE2 (on
AWS-LC) and BLAKE3 on the stack.

Outputs that act as keys (HMAC, HKDF, the TLS 1.2 PRF, PBKDF2, BLAKE3 key derivation, HPKE exports and key exchange
secrets) are `secret_buffer`. MAC tags meant for the wire (`blake2s_mac_128`, `blake2s_mac_256`,
`legacy::hmac_sha1`) and digests are ordinary arrays or vectors. Every function whose only effect is its return
value is `[[nodiscard]]`, so an ignored verification result or a forgotten `finish()` warns.

## Hashes and key derivation

| Operation | API |
|:--|:--|
| Digest size and one-shot digest | `hash_size(hash)` (32 for SHA-256 and the 256-bit hashes, 48 for SHA-384, 64 for SHA-512), `digest(hash, message)`, `digest(hash, message, output)` into caller storage |
| Incremental digest | `hash_context(hash)`; `finish()`, or `finish(output)` and `reset()` to reuse the context |
| HMAC | `hmac(hash, key, message)`, `hmac_context(hash, key)` |
| Constant-time HMAC verification | `verify_hmac(hash, key, message, tag, expected_tag_size)` |
| RFC 5869 derivation | `hkdf_extract(hash, salt, input)`, `hkdf_expand(hash, secret, info, size)` |
| PBKDF2-HMAC with SHA-2 | `pbkdf2(hash, password, salt, iterations, size)` |
| Native keyed BLAKE2s | `blake2s_mac_128(key, message)`, `blake2s_mac_256(key, message)` |
| Constant-time BLAKE2s verification | `verify_blake2s_mac_128(key, message, tag)`, `verify_blake2s_mac_256(key, message, tag)` |
| BLAKE3 key derivation | `blake3_derive_key(context, material, size)` |
| TLS 1.2 PRF (RFC 5246 section 5) | `tls12_prf(hash, secret, label, seed, size)` |

`hash` selects SHA-256, SHA-384, SHA-512, BLAKE2s-256, BLAKE2b-256 or BLAKE3 with a 32-byte digest.
Each supports incremental hashing, HMAC and HKDF. WireGuard uses `hash::blake2s_256` for HKDF. Native keyed
BLAKE2s takes a 1- to 32-byte key and sets the digest size to 16 or 32 bytes as a hash parameter. For
HMAC-BLAKE3, PACE uses the 64-byte compression block and the 32-byte digest. Use `blake3_derive_key` for
protocols that specify BLAKE3's native derivation mode. Its context is a protocol-specific string and
`size` selects the output length in bytes.

HKDF permits an empty salt or info and up to 255 digest blocks of output. On both providers,
`hkdf_expand` and `legacy::hkdf_expand_sha1` accept up to 32 KiB (32,768 bytes) of info. Larger
values throw `std::length_error`. OpenSSL performs SHA-2 expansion through its HKDF provider.

Since 1.5.0, `pbkdf2` returns a `secret_buffer` of `size` bytes. Both the password and the salt are
byte spans and may contain zeroes. Use SHA-256, SHA-384 or SHA-512. Other hashes, an iteration
count outside 1 to `INT_MAX`, or zero output bytes throw `std::invalid_argument`. A password, salt or
output length above `INT_MAX` throws `std::length_error`. The legacy SHA-1 API retains its existing behavior.

Run this synchronous function off the I/O thread. For protocol interoperability use the agreed
iteration count, as in [SCRAM-SHA-256](https://www.rfc-editor.org/rfc/rfc7677.html#section-3).
For password storage using PBKDF2-HMAC-SHA-256,
[OWASP recommends at least 600,000 iterations](https://cheatsheetseries.owasp.org/cheatsheets/Password_Storage_Cheat_Sheet.html#pbkdf2).

`tls12_prf` takes a SHA-2 `hash` (`std::invalid_argument` for another) and a text `label`, and returns `size`
bytes (none when `size` is 0) as a `secret_buffer`. The OpenSSL backend passes the label and seed directly
to the provider's TLS1-PRF implementation in a single derivation call.

The keyed BLAKE2s verifiers require exactly 16 or 32 bytes respectively. For HMAC verification,
supply the protocol's expected tag size independently of the received tag. Verification checks an
exact-length tag against the corresponding HMAC prefix and rejects empty tags.

## Packet and block ciphers

| Type | Key and data |
|:--|:--|
| `aead(cipher, direction, key)` | AES-128-GCM, AES-256-GCM or ChaCha20-Poly1305 with a `key_size(cipher)`-byte key (16, 32 or 32). `aead::nonce_size` (12) and `aead::tag_size` (16) |
| `xchacha20_poly1305(direction, key)` | 32-byte key, `nonce_size` (24) and `tag_size` (16) |
| `aes_block(direction, key)` | AES-128/192/256 ECB permutation via `operator()(block)`, one 16-byte block per call |
| `aes_cbc(direction, key)` | AES-128/192/256 CBC via `crypt(iv, data)`, 16-byte IV and whole blocks in place |

Both AEAD types use `seal(nonce, aad, packet)` and `[[nodiscard]] bool open(nonce, aad, packet)`. A context has one
direction: `seal` on a decrypting context and `open` on an encrypting one throw `std::logic_error`. An authentication
failure is the `false` result of `open`, never an exception. A key of the wrong size throws
`std::invalid_argument`. Reserve the last 16 bytes of the packet for the tag. Use a fresh nonce for each seal with a given key. A packet shorter than the tag
fails to open. Authentication failure erases the whole packet when it contains a tag. With XChaCha20,
the payload (excluding the tag) and AAD may each be at most `INT_MAX` bytes. Larger inputs throw
`std::length_error` before the provider runs, leaving the packet intact.

AES-CBC has no padding or authentication. Use an independent MAC key and authenticate the protocol-defined
bytes, including the IV and ciphertext, before decrypting or inspecting padding. Each CBC encryption
under a given key needs a fresh, unpredictable IV generated according to the protocol. Each `crypt`
call initializes the chain with the supplied IV. [Opening an authenticated CBC packet](../../guides/crypto-packets.md)

The constructors take the direction first and the key material after it, as `aead` and `xchacha20_poly1305` do.

### QUIC header protection

```cpp
class header_protection
{
public:
    header_protection(cipher algorithm, std::span<const std::byte> key);
    std::array<std::byte, 5> mask(std::span<const std::byte, 16> sample);
};
std::array<std::byte, 5> header_mask(cipher algorithm, std::span<const std::byte> key,
                                     std::span<const std::byte, 16> sample);
```

RFC 9001 section 5.4 header protection: AES-ECB for the AES-GCM ciphers and ChaCha20 for ChaCha20-Poly1305, with a
`key_size(algorithm)`-byte key (`std::invalid_argument` otherwise). `mask(sample)` returns the five mask bytes for the
16-byte sample that starts four bytes after the packet number; the key is set once, so each call costs one block
operation. `header_mask` is the one-off form.

## TLS key exchange and X25519

```cpp
enum class named_group : std::uint16_t { p256 = 23, p384 = 24, x25519 = 29, x25519_mlkem768 = 0x11ec };
struct exchange_result { std::vector<std::byte> share; secret_buffer secret; };

class key_exchange
{
public:
    explicit key_exchange(named_group group);
    std::vector<std::byte> offer() const;
    secret_buffer finish(std::span<const std::byte> peer_share) const;
    static exchange_result accept(named_group group, std::span<const std::byte> peer_share);
};

std::array<std::byte, 32> x25519_public(std::span<const std::byte, 32> private_key);
secret_buffer x25519_shared(std::span<const std::byte, 32> private_key, std::span<const std::byte> public_key);
```

`named_group` holds TLS NamedGroup code points (RFC 8446 section 4.2.7). `key_exchange(group)` generates a fresh
ephemeral key; `offer()` returns the `key_exchange` bytes of a KeyShareEntry, in the TLS encoding (the 32-byte X25519
key, the uncompressed P-256 or P-384 point, or the 1184-byte ML-KEM-768 key followed by the X25519 key for
`x25519_mlkem768`). `finish(peer_share)` returns the shared secret for the peer's entry. `accept(group, peer_share)` is
the responder side in one step: `exchange_result::share` is the entry to send back and `secret` the shared secret.
For `x25519_mlkem768` the initiator's offer is the ML-KEM-768 encapsulation key and the responder's share the
1088-byte ciphertext, each followed by the X25519 key. Use a new exchange for each handshake.

`x25519_public` returns the RFC 7748 public key of a 32-byte private scalar, and `x25519_shared` the 32-byte shared
secret with a peer's 32-byte public key.

A peer share or public key that is invalid (wrong size, not on the curve, or one that yields an all-zero X25519
result) throws `std::system_error` whose code compares equal to `std::errc::protocol_error`, like other peer input.

## HPKE

```cpp
class hpke
{
public:
    static hpke sender(cipher algorithm, std::span<const std::byte> recipient_public, std::span<const std::byte> info);
    static hpke recipient(cipher algorithm, std::span<const std::byte, 32> private_key,
                          std::span<const std::byte> encapsulated, std::span<const std::byte> info);
    std::array<std::byte, 32> encapsulated_key() const;
    std::vector<std::byte> seal(std::span<const std::byte> aad, std::span<const std::byte> plaintext);
    std::optional<std::vector<std::byte>> open(std::span<const std::byte> aad, std::span<const std::byte> ciphertext);
    secret_buffer export_secret(std::span<const std::byte> context, std::size_t length) const;
};
```

RFC 9180 HPKE in base mode only, with DHKEM(X25519, HKDF-SHA256), HKDF-SHA256 and `cipher::aes_128_gcm` or
`cipher::chacha20_poly1305` (`std::invalid_argument` for `aes_256_gcm`). `sender` encapsulates to a 32-byte X25519
public key; send `encapsulated_key()` with the first message. `recipient` decapsulates it with the matching private
key. A key that is invalid, including one of the wrong size, throws `std::system_error(protocol_error)`.

Messages use consecutive sequence numbers. `seal` returns the ciphertext followed by a 16-byte tag. `open` returns
the plaintext, or nothing when authentication fails; a failed `open` does not consume a sequence number, so the next
message can still be opened. After 2^96 - 1 messages the context throws `std::overflow_error`. `export_secret`
derives `length` bytes (at most 255 × 32) for `context`. ECH in the TLS module uses this type.

```cpp
using namespace pace::crypto;
auto sender = hpke::sender(cipher::aes_128_gcm, recipient_public, pace::as_bytes("app info"));
const auto enc = sender.encapsulated_key();
const auto sealed = sender.seal({}, pace::as_bytes("hello"));

auto receiver = hpke::recipient(cipher::aes_128_gcm, recipient_private, enc, pace::as_bytes("app info"));
if (const auto plaintext = receiver.open({}, sealed))
{
    // *plaintext holds "hello"
}
```

## Certificates and signatures

```cpp
using certificate_chain = std::vector<std::vector<std::byte>>; // DER, leaf first
certificate_chain certificates_from_pem(std::string_view pem);
certificate_info inspect_certificate(std::span<const std::byte> certificate);
bool matches_identity(std::span<const std::byte> certificate, std::string_view name);
std::array<std::byte, 32> spki_sha256(std::span<const std::byte> certificate);
bool verify_signature(std::span<const std::byte> certificate, signature_scheme scheme,
                      std::span<const std::byte> message, std::span<const std::byte> signature);
```

Since 1.5.0, `inspect_certificate` reads one DER certificate and returns an owned `certificate_info`.
Reading metadata does not verify the signature, chain, name or validity period. Check `peer_verified()`
on a [TLS connection](../tls/README.md) or validate the chain with `trust_store` before using its identity.

| Fields | Contents |
|:--|:--|
| `serial_number` | Unsigned big-endian bytes without the DER sign pad. |
| `subject`, `issuer` | Escaped display text. Compare a verified SAN or the corresponding `subject_der` or `issuer_der` bytes when making authorization decisions. |
| `dns_names`, `email_addresses`, `uris` | Subject alternative names in certificate order within each type. Embedded NULs, control characters and non-ASCII octets in these fields are rejected. |
| `ip_addresses` | Each address holds four or sixteen bytes in network order. No networking module is required. |
| `not_before`, `not_after` | UTC instants as `std::chrono::sys_seconds`, including dates in year 1. |
| `is_ca`, `extended_key_usages` | Basic Constraints CA flag and dotted decimal Extended Key Usage OIDs. Missing extensions give false or an empty vector. |

Malformed input and duplicate or malformed inspected extensions throw `std::invalid_argument`.

`certificates_from_pem` parses text made only of CERTIFICATE blocks into DER certificates and throws
`std::invalid_argument` for anything else, for a block that does not parse or for no certificate. `matches_identity`
reports whether a DER certificate is valid for `name`: a DNS name is matched against the subject alternative names,
where a wildcard covers a whole leftmost label only (`*.example.com`, not `w*.example.com`); an IPv4 or IPv6 literal is
matched against the IP addresses. The subject's common name is never consulted, with either provider, and a `name`
that is empty, starts with a dot or contains a NUL matches no certificate. `spki_sha256` returns the SHA-256 of the certificate's DER SubjectPublicKeyInfo, the
value `tls::config::spki_pin` expects. `verify_signature` checks a signature with the certificate's public key and
returns `false` for a bad signature or a key that does not fit the scheme. A `certificate` argument must hold one DER
certificate: an empty or unparsable one throws `std::invalid_argument`, and so does a certificate whose public key does
not decode in `verify_signature`.

`signature_scheme` holds the TLS SignatureScheme code points PACE signs and verifies: `rsa_pkcs1_sha256`,
`rsa_pkcs1_sha384`, `ecdsa_p256_sha256`, `ecdsa_p384_sha384`, `rsa_pss_rsae_sha256`, `rsa_pss_rsae_sha384`,
`ed25519`, `rsa_pss_pss_sha256` and `rsa_pss_pss_sha384`.

### Credentials

```cpp
class credentials
{
public:
    credentials(certificate_chain chain, std::span<const std::byte> private_key);
    credentials(certificate_chain chain, std::span<const std::byte> private_key, std::string password);
    using signing_callback = std::function<std::vector<std::byte>(signature_scheme, std::span<const std::byte>)>;
    credentials(certificate_chain chain, signing_callback sign);
    static std::shared_ptr<const credentials> self_signed_p256();
    static std::shared_ptr<const credentials> from_pem_files(const std::filesystem::path& chain,
                                                             const std::filesystem::path& key);
    const certificate_chain& chain() const noexcept;
    bool supports(signature_scheme scheme) const;
    std::vector<std::byte> sign(signature_scheme scheme, std::span<const std::byte> message) const;
};
```

`self_signed_p256()` generates a new P-256 key and a one-day self-signed leaf on each call. Use it for WebRTC sessions that exchange certificate fingerprints over authenticated signaling.

A certificate chain, leaf first, and what proves possession of the leaf's key. The private key is unencrypted PEM or
DER; the second constructor takes an encrypted PEM key (for example PKCS#8 with PBES2) and its password, and wipes
its own copy of the password after loading (the caller's string is the caller's to wipe). An empty chain, input that
does not parse or a key that does not match the leaf throws `std::invalid_argument`.

The third constructor delegates signing to an external key, such as an HSM or a remote service. The callback gets
the selected scheme and the message to sign and returns the signature, or throws. It runs synchronously on the
context of the handshake that needs it, so it must not block; a signature that does not verify against the leaf
throws `std::runtime_error` from the handshake. An empty chain or callback, or a certificate that does not parse,
throws `std::invalid_argument`.

`from_pem_files` loads a PEM chain and an unencrypted PEM key. An unreadable file throws `std::system_error` with the
operating system's code (`no_such_file_or_directory`, `permission_denied`, …); invalid PEM, an empty key file or a
mismatched key throws `std::invalid_argument`, as `certificates_from_pem` does. `supports(scheme)` reports whether
the key can sign with `scheme`; `sign` signs `message` with it (call `supports` first: an unsupported scheme throws
`std::invalid_argument`).

`credentials` is not copyable or movable. TLS configurations hold it as `std::shared_ptr<const credentials>`, and its
`const` members may be used from several threads at once.

### Trust stores

```cpp
enum class trust_roots { system, none };

class trust_store
{
public:
    static std::shared_ptr<const trust_store> system_default();
    explicit trust_store(trust_roots initial = trust_roots::system);
    void add_root(std::span<const std::byte> certificate);
    std::shared_ptr<const trust_store> with_roots(const certificate_chain& additional) const;
    std::shared_ptr<const trust_store> with_roots_from_pem_file(const std::filesystem::path& path) const;
    void verify_server(const certificate_chain& chain, std::string_view peer_name,
                       std::span<const std::byte> stapled_ocsp = {}) const;
};
```

Trust anchors for verifying servers. `system_default()` returns the shared, read-only store of platform roots, loaded on
first successful use ([TLS: platform roots](../tls/README.md#platform-roots)). `trust_store(trust_roots::none)` starts
empty and never consults the platform; `trust_roots::system` starts with the platform roots. `add_root` adds a DER root
(one that does not parse throws `std::invalid_argument`), and only before the store is shared: a store that a
configuration or connection uses must not change. To extend a shared store, `with_roots` and `with_roots_from_pem_file`
return an independent store with the additional anchors. The file form reports errors as `credentials::from_pem_files`
does.

`verify_server` verifies a chain a server presented, leaf first, for `peer_name` (a DNS name or an IP literal), and
an optional stapled OCSP response. An untrusted or invalid chain, a name mismatch or an invalid OCSP response throws
`std::system_error(protocol_error)` with the reason in the message. The name is matched as by `matches_identity`; a
`peer_name` that is empty, starts with a dot or contains a NUL throws `std::invalid_argument`. The TLS module calls it during handshakes.

`trust_store` is not copyable or movable; share it as `std::shared_ptr<const trust_store>`. Its `const` members may
be used from several threads at once.

## IKE and Ed25519

`ike_key_exchange(ike_group)` generates an ephemeral private key. Send `offer()` as the Key Exchange
payload's public value, then pass the peer's public value to `finish(peer_share)` to obtain a shared secret.

| `ike_group` | Public value | Shared secret |
|:--|:--|:--|
| `modp2048` (14) | 256-byte big-endian integer | 256-byte big-endian integer |
| `ecp256` (19) | 32-byte X followed by 32-byte Y | 32-byte X |
| `ecp384` (20) | 48-byte X followed by 48-byte Y | 48-byte X |

All values retain leading zeroes. MODP derives and encodes its shared secret at fixed width. Its private
exponent is wiped on release and uses OpenSSL's secure heap when the application enables it. The ECP wire
values follow RFC 5903 and carry coordinates directly. Use a fresh exchange object for each handshake.
The TLS `key_exchange` API uses its own `named_group` enum and encoding. It does not expose its private key; a TLS
client's ClientHello hook reads its ephemeral keys through `tls::client_hello_builder::ephemeral_private_key`
([TLS reference](../tls/README.md#finalizing-the-clienthello)).

`ed25519_public(seed)` returns the 32-byte public key from a 32-byte Ed25519 seed.
`ed25519_sign(seed, message)` returns a 64-byte detached signature.
`ed25519_verify(public_key, message, signature)` requires a canonically encoded 32-byte public
key of prime order and rejects the identity. These operations use pure Ed25519 as defined in RFC 8032.

## ML-DSA-65

ML-DSA-65 is the post-quantum signature of FIPS 204, used for example by REALITY's optional `mldsa65Seed` server
proof. A private key is its 32-byte key generation seed (ξ), the same seed that Go's `crypto/mldsa`
`NewPrivateKey(mldsa.MLDSA65(), seed)` takes.

| API | Result |
|:--|:--|
| `std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed)` | The 1952-byte encoded public key |
| `std::vector<std::byte> mldsa65_sign(seed, message, context = {}, mldsa_signing mode = mldsa_signing::hedged)` | A 3309-byte signature |
| `bool mldsa65_verify(public_key, message, signature, context = {})` | Whether `signature` is valid for `message` and `context` |

`mldsa65_sign` signs `message` itself in pure (not pre-hash) mode. `mode` chooses the per-signature randomness:

| `mldsa_signing` | Randomness | Providers |
|:--|:--|:--|
| `hedged` (default) | 32 fresh random bytes from the provider's generator, mixed with the key | OpenSSL 3.5, OpenSSL 4, AWS-LC |
| `deterministic` | 32 zero bytes | OpenSSL 3.5, OpenSSL 4, optional Botan 3.14.0 |

FIPS 204 recommends the hedged variant: every signature differs, even of the same message, and a signer that is made
to fault while signing does not repeat the computation an attacker could compare against an earlier signature to
learn the key. The deterministic variant gives the same signature for the same seed, message and context, byte for
byte the one Go's `SignDeterministic(message, &mldsa.Options{Context: ...})` returns; use it only where a protocol
or test needs that reproducible signature. Both variants verify the same way, so a verifier cannot tell them apart.

The context string separates uses of one key and must be passed again to verify; it is at most 255 bytes, and a
longer one makes `mldsa65_sign` throw `std::length_error`. A `mode` that is neither enumerator throws
`std::invalid_argument`. `mldsa65_verify` returns `false` for a public key that is not 1952 bytes, a signature that
is not 3309 bytes, a context longer than 255 bytes or a signature that does not verify. A provider failure throws
`std::runtime_error`.

Each `mldsa65_sign` call derives the key from the seed again, adding the cost of a key generation to every
signature; the API keeps no key object.

All three providers use only their public interfaces and compute the same keys, and each verifies the others'
signatures. OpenSSL imports the seed with `OSSL_PKEY_PARAM_ML_DSA_SEED`, passes the context string and, for
`deterministic`, `OSSL_SIGNATURE_PARAM_DETERMINISTIC`; if the provider that implements ML-DSA-65 cannot take a
parameter PACE passes, signing (and verifying with a context) throws `std::system_error(operation_not_supported)`
instead of silently signing with randomness or without the context. AWS-LC's public interface signs ML-DSA only
with fresh randomness. With the default `--mldsa_backend=native`, AWS-LC rejects
`deterministic` with `std::system_error(operation_not_supported)`.

### Optional deterministic signer

`provider_name()` identifies the primary library. Check
`supports_mldsa65_signing(mldsa_signing::deterministic)` before enabling a feature
that needs reproducible signatures. The query reports advertised support. Calls can still fail.
To keep AWS-LC for TLS, key derivation, randomized signatures and verification, configure a source build with

```sh
xmake f -m release --tls=y --crypto=aws-lc --mldsa_backend=botan --tests=y -y
xmake build pace_crypto_tests
xmake run pace_crypto_tests
```

Only an explicit deterministic request uses [Botan 3.14.0](https://botan.randombit.net/handbook/api_ref/pubkey.html).
Its public signature options support a binary context. The adapter imports the same 32-byte seed
and never retries with a different mode. The default build has no Botan dependency.

## Legacy interoperability

Use `pace::crypto::legacy` for protocols that require the following algorithms.

| API | Operation |
|:--|:--|
| `sha1(message)`, `md5(message)` | 20-byte SHA-1 and 16-byte MD5 digests |
| `sha1_context()`, `md5_context()`, `hmac_sha1_context(key)` | Incremental SHA-1, MD5 and HMAC-SHA1 |
| `hmac_sha1(key, message)`, `verify_hmac_sha1(key, message, tag, expected_tag_size)` | 20-byte HMAC-SHA1 and constant-time verification |
| `hkdf_extract_sha1(salt, input)`, `hkdf_expand_sha1(secret, info, size)` | HKDF using HMAC-SHA1 |
| `pbkdf2_hmac_sha1(password, salt, iterations, size)` | PBKDF2 with a positive iteration count and byte-string password |
| `aes_cfb128(direction, key, iv)` | AES-128/256 CFB128 with a 16-byte IV and in-place `update(data)` |

Start each CFB128 encryption stream under a given key with a fresh, unpredictable IV generated
according to the protocol. The stream retains feedback across calls. An update may end anywhere within
a block. A CFB128 update over `INT_MAX` bytes throws before processing input. The context stays usable
and the input is untouched. A provider update failure consumes the context. Discard the data passed to
that update and create a new context.

## Errors

The module follows the [error rules](../errors.md):

- Invalid arguments, such as a key of the wrong size or malformed PEM, throw `std::invalid_argument`. Inputs
  exceeding an implementation or algorithm limit throw `std::length_error`.
- Input from a peer that is invalid (a key share, an HPKE encapsulated key, a presented certificate chain or OCSP
  response) throws `std::system_error` whose code compares equal to `std::errc::protocol_error`.
- Verification results are values: MAC, signature and AEAD verification return `false`, and `hpke::open` returns an
  empty optional, for an invalid tag, signature or ciphertext.
- An unreadable file throws `std::system_error` with the operating system's code. A provider failure throws
  `std::runtime_error`.
- Using a moved-from or consumed context, or calling `seal`/`open` against a context's direction, throws
  `std::logic_error`. An exhausted HPKE sequence throws `std::overflow_error`.

## Vendored code

AWS-LC builds use the BLAKE2s C reference implementation at revision
`ed1974ea83433eba7b2d95c5dcd9ac33cb847913` under CC0-1.0. OpenSSL supplies BLAKE2s and keyed
BLAKE2s directly. Both providers supply BLAKE2b-256.
[BLAKE2s source](https://github.com/BLAKE2/BLAKE2/tree/ed1974ea83433eba7b2d95c5dcd9ac33cb847913/ref)

Both builds use the portable BLAKE3 C implementation from version 1.8.2 under CC0-1.0.
The vendored files carry the licence. PACE prefixes their linked symbols and clears the temporary BLAKE3
derivation context, keys and compression scratch, plus the vendored keyed BLAKE2s compression scratch.
[BLAKE3 source](https://github.com/BLAKE3-team/BLAKE3/tree/1.8.2/c)

Both builds use the fixed-width i31 Montgomery exponentiation and export routines from BearSSL 0.6
under the MIT licence for MODP group 14. The crypto package installs the BearSSL, BLAKE2 and BLAKE3
licences under `share/licenses/pace/`.
[BearSSL i31 design](https://www.bearssl.org/bigint.html)
