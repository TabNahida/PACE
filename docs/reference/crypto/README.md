# Crypto

[简体中文](README.zh.md) · [Reference](../README.md)

`<pace/crypto.hpp>` exposes synchronous cryptographic primitives in `pace::crypto`. Enable `tls = true` in the
`pace` package to use the module. QUIC and HTTP/3 also enable it. Both `crypto = "openssl"` and
`crypto = "aws-lc"` provide the same API. With named modules, use `import pace.crypto;`.

## Types and ownership

`bytes` is a read-only span of `std::uint8_t`. `buffer` is an owning vector of bytes. Constructors read or
copy keys during the call, so the caller can erase its copy after construction. A returned `buffer` or
array belongs to the caller. Use `erase` on caller-owned keys and shared secrets once they are no longer
needed. `random_bytes` fills a writable span with cryptographic randomness.

Use a separate context for each concurrent operation. Contexts with move operations transfer ownership and
can be recreated once moved from. `hash_context` and `hmac_context` accept any number of `update(bytes)`
calls, including empty input. `finish()` returns the result and consumes the context.

## Hashes and key derivation

| Operation | API |
|:--|:--|
| Digest size and one-shot digest | `hash_size(hash)`, `digest(hash, message)` |
| Incremental digest | `hash_context(hash)` |
| HMAC | `hmac(hash, key, message)`, `hmac_context(hash, key)` |
| Constant-time HMAC verification | `verify_hmac(hash, key, message, tag, expected_tag_size)` |
| RFC 5869 derivation | `hkdf_extract(hash, salt, input)`, `hkdf_expand(hash, secret, info, size)` |
| Native keyed BLAKE2s | `blake2s_mac_128(key, message)`, `blake2s_mac_256(key, message)` |
| BLAKE3 key derivation | `blake3_derive_key(context, material, size)` |

`hash` selects SHA-256, SHA-384, SHA-512, BLAKE2s-256, BLAKE2b-256 or BLAKE3 with a 32-byte digest.
Each supports incremental hashing, HMAC and HKDF. WireGuard uses `hash::blake2s_256` for HKDF. Native keyed
BLAKE2s takes a 1- to 32-byte key and sets the digest size to 16 or 32 bytes as a hash parameter. For
HMAC-BLAKE3, PACE uses the 64-byte compression block and the 32-byte digest. Use `blake3_derive_key` for
protocols that specify BLAKE3's native derivation mode. Its context is a protocol-specific string and
`size` selects the output length in bytes.

HKDF permits an empty salt or info and up to 255 digest blocks of output. For HMAC verification, supply the
protocol's expected tag size independently of the received tag. Verification checks an exact-length tag
against the corresponding prefix of the HMAC, and rejects empty tags.

## Packet and block ciphers

| Type | Key and data |
|:--|:--|
| `aead(cipher, direction, key)` | AES-128-GCM, AES-256-GCM or ChaCha20-Poly1305. 12-byte nonce and 16-byte tag |
| `xchacha20_poly1305(direction, key)` | 32-byte key, 24-byte nonce and 16-byte tag |
| `aes_block(key, direction)` | AES-128/192/256 ECB permutation via `operator()(block)`, one 16-byte block per call |
| `aes_cbc(key, direction)` | AES-128/192/256 CBC via `crypt(iv, data)`, 16-byte IV and whole blocks in place |

Both AEAD types use `seal(nonce, aad, packet)` and `open(nonce, aad, packet)`. Reserve the last 16 bytes
of the packet for the tag. Use a fresh nonce for each seal with a given key. A packet shorter than the tag
fails to open. Authentication failure erases the whole packet when it contains a tag.

AES-CBC has no padding or authentication. Use an independent MAC key and authenticate the protocol-defined
bytes, including the IV and ciphertext, before decrypting or inspecting padding. Each `crypt` call
initializes the chain with its own IV. See [Opening an authenticated CBC packet](../../guides/crypto-packets.md).

## IKE and Ed25519

`ike_key_exchange(ike_group)` generates an ephemeral private key. Send `offer()` as the Key Exchange
payload's public value, then pass the peer's public value to `finish(peer_share)` to obtain a shared secret.

| `ike_group` | Public value | Shared secret |
|:--|:--|:--|
| `modp2048` (14) | 256-byte big-endian integer | 256-byte big-endian integer |
| `ecp256` (19) | 32-byte X followed by 32-byte Y | 32-byte X |
| `ecp384` (20) | 48-byte X followed by 48-byte Y | 48-byte X |

All values retain leading zeroes. The ECP wire values follow RFC 5903 and carry coordinates directly. Use a
fresh exchange object for each handshake. The TLS `key_exchange` API uses its own `group` enum and
encoding.

`ed25519_public(seed)` returns the 32-byte public key from a 32-byte Ed25519 seed.
`ed25519_sign(seed, message)` returns a 64-byte detached signature.
`ed25519_verify(public_key, message, proof)` accepts a raw 32-byte public key.
These operations use pure Ed25519 as defined in RFC 8032.

## Legacy interoperability

Use `pace::crypto::legacy` for protocols that require the following algorithms.

| API | Operation |
|:--|:--|
| `sha1(message)`, `md5(message)` | 20-byte SHA-1 and 16-byte MD5 digests |
| `new_sha1()`, `new_md5()`, `new_hmac_sha1(key)` | Incremental SHA-1, MD5 and HMAC-SHA1 |
| `hmac_sha1(key, message)`, `verify_hmac_sha1(key, message, tag, expected_tag_size)` | 20-byte HMAC-SHA1 and constant-time verification |
| `hkdf_extract_sha1(salt, input)`, `hkdf_expand_sha1(secret, info, size)` | HKDF using HMAC-SHA1 |
| `pbkdf2_hmac_sha1(password, salt, iterations, size)` | PBKDF2 with a positive iteration count and byte-string password |
| `aes_cfb128(key, direction, iv)` | AES-128/256 CFB128 with a 16-byte IV and in-place `update(data)` |

The CFB128 stream retains feedback across calls. An update may end anywhere within a block.

## Errors

Invalid arguments throw `std::invalid_argument`. Inputs exceeding an implementation or algorithm limit
throw `std::length_error`. Invalid peer key shares and provider failures throw `std::runtime_error`.
Consuming an already finished hash or MAC context throws `std::logic_error`. Authentication and signature
verification return `false` for invalid tags or signatures.

## Vendored code

AWS-LC builds use the BLAKE2s C reference implementation at revision
`ed1974ea83433eba7b2d95c5dcd9ac33cb847913` under CC0-1.0. OpenSSL supplies BLAKE2s and keyed
BLAKE2s directly. Both providers supply BLAKE2b-256.
[BLAKE2s source](https://github.com/BLAKE2/BLAKE2/tree/ed1974ea83433eba7b2d95c5dcd9ac33cb847913/ref)

Both builds use the portable BLAKE3 C implementation from version 1.8.2 under CC0-1.0.
The vendored files carry the licence. PACE prefixes their linked symbols and clears the temporary BLAKE3
derivation context and keys. [BLAKE3 source](https://github.com/BLAKE3-team/BLAKE3/tree/1.8.2/c)
