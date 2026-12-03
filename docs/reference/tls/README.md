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
  platform roots, loaded on first use. On Windows, both providers load these roots from the Windows ROOT
  certificate store. To trust only application roots, initialize `trust` with
  `std::make_shared<pace::crypto::trust_store>(false)`. `load_verify_file(config, path)` and
  `load_verify_pem(config, pem)` extend the configured store, including platform roots when `trust` is empty.
  The PEM input can be released after the call. Empty or mixed-content PEM throws `std::invalid_argument`.
- **Verification.** Set one of `certificate_pin`, `spki_pin` or `verify_peer` to replace CA verification.
  Pins are SHA-256 digests of the leaf certificate DER or its DER SubjectPublicKeyInfo.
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
  unencrypted private key. Unreadable files, invalid PEM blocks and mismatched keys report
  `std::system_error` with `std::errc::protocol_error`. A failed load leaves the previous identity in place.
  You can supply `identity` directly, including credentials with an external signing callback.
  `select_identity` runs with the authenticated ECH inner ClientHello, or the ordinary ClientHello.
- **ALPN.** `alpn` lists protocols in preference order. A server selects its first match from the offered
  list. An empty list disables negotiation. If both lists are present and disjoint, the handshake fails.
  Each identifier is 1–255 bytes and the encoded list can occupy up to 65535 bytes.
- **Protocol.** Defaults negotiate TLS 1.2 or 1.3, with hybrid X25519MLKEM768 preferred in TLS 1.3. Set
  `hybrid = false` for classical groups. `version` can restrict TCP to one version. QUIC uses TLS 1.3.
  `record_size_limit` bounds incoming protected plaintext. Enable TLS 1.3 certificate compression with
  `certificate_compression = "zlib"` or `"brotli"`.
- **Diagnostics.** `key_log` receives NSS-format lines without a trailing newline. These contain connection
  secrets. Exceptions from the callback are ignored.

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
versions, cipher suites and key shares, in wire order. A thrown callback rejects the handshake.

| `client_hello_action` | Effect |
|:--|:--|
| `proceed()` | Apply the ordinary SNI policy |
| `select(config)` | Retain and use a snapshot of the selected configuration, bypassing the SNI table |
| `reject()` | Send a fatal handshake alert |
| `handoff()` | Pause for `handshake_with_handoff<Transport>()` without sending TLS bytes |

A handoff returns the original transport and a string containing every byte already read, including the
constructor prefix. When continuing with a TLS handshake on another stream, pass the string as `pre_read`.
Use `inspect_client_hello` when borrowing a transport for inspection and routing it yourself.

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

Pass any owned `byte_stream` to the stream constructor. Use `pre_read` for TLS record bytes already
consumed from that transport. An adapter that serializes I/O declares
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
std::optional<pace::crypto::buffer> record;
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
task<std::string> async_exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                                 std::size_t reply_size, client_options options = {});
std::string exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                     std::size_t reply_size, client_options options = {});
```

`connect` verifies `expected_name` on the running context. Pass `{.tls = &configuration}` for custom settings.
`accept` owns the accepted transport and borrows the configuration through task completion. The two
exchange calls use one budget for TCP connect, TLS handshake, request, exact-length reply and shutdown.
`max_reply_size` defaults to 1 MiB, and the blocking form defaults to a 30-second total budget.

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
