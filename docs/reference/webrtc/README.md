# WebRTC DataChannels

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::webrtc` is an experimental data-only endpoint. It speaks ICE over UDP, DTLS 1.2 and SCTP with
in-band channel negotiation. Either peer can offer and either peer can open channels. There is one active
application media section and one SCTP association. Media tracks, SCTP message interleaving, externally
negotiated channel IDs and a hosted signaling service are outside this API.

Build with `--webrtc=y`, include `<pace/webrtc.hpp>` (`PACE_HAS_WEBRTC`), link `pace_webrtc` or import
`pace.webrtc`. This enables [P2P](../p2p/README.md) and DNS. Only the [browser example](../../../examples/webrtc/README.md)
needs WebSocket. Browser traffic always uses authenticated DTLS.

## Synopsis

| Step | Inputs | Result |
|:--|:--|:--|
| Exchange authenticated signaling | `data_description` and local ICE candidates | Parsed `remote_session` |
| Nominate | Authorized numeric candidates and `ice_role` | A running `udp_session` |
| Authenticate | Local identity and both descriptions | `dtls_session` |
| Associate | DTLS connection and both descriptions | A running `sctp_association` |
| Open or accept | Label, protocol and delivery settings | `data_channel` |

## Types and functions

### Signaling and ICE

The application supplies confidential, authenticated signaling. Create a P-256 identity and advertise its
leaf DER hash with `certificate_fingerprint`. `matches_fingerprint` compares a certificate against the SDP.
`open_dtls` also checks proof of key ownership during the handshake.

- Set `data_description` fields for ICE credentials, media ID, fingerprint, setup role, SCTP port and
  receive size. Offer `actpass` and answer `active` or `passive`. Use `format_description` for a single
  bound address, `format_gathered` for a complete set or `format_trickle` followed by `format_candidate`.
- `remote_session::set_description` parses the SDP. `add_candidate` can precede it. An empty string means
  end-of-candidates. Duplicate or non-UDP candidates return false. `peer()` returns a snapshot. Parsing
  performs no network I/O. Use `resolve_mdns` on a chosen interface for a single-label `.local` address.
  A timeout returns `std::nullopt`. Filter **all** destinations before initiating checks.
- The namespace re-exports the [P2P](../p2p/README.md) names `credentials`, `make_credentials`, `candidate`,
  `binding_transaction`, `endpoint_policy`, `remote_candidates`, `gather`, `check_pair`, `connect`, `ice_role`, `udp_session` and `open_udp`, and the
  relay APIs `turn_server`, `allocate_turn`, `turn_allocation`, `open_turn`, `ice_options`, `with_relay` and
  `open_ice`. For DTLS use a managed session. Start its `run()` task before the handshake.
- On restart keep the local origin ID and increment the SDP version. `remote_session::restart` returns a
  separate generation. It requires new credentials and unchanged media ID, fingerprint, setup, SCTP port
  and message limit. Nominate a replacement with the same role and call `udp_session::restart` before
  committing the new descriptions. Keep DTLS and SCTP running.

### DTLS and SCTP

`receive_client_hello` consumes a passive first flight and returns a `dtls_client_hello` for diagnostics.
For an application connection start with `open_dtls` on a fresh path. It authenticates both endpoints and
returns a session with `active()` and `peer_certificates()`. The DTLS client opens even stream IDs, the
server odd. This depends on the DTLS role, independently of the ICE role.

Following [RFC 6347 Section 4.1.1](https://www.rfc-editor.org/rfc/rfc6347.html#section-4.1.1), PACE groups
complete handshake records into UDP datagrams of at most 1200 bytes. Keeping `ChangeCipherSpec` and
`Finished` together avoids reordering them on the wire. Each record retains its own sequence number.

For raw encrypted datagrams, use `dtls_session::send` and `receive` with one reader and one writer.
For [DataChannels](https://www.rfc-editor.org/rfc/rfc8831.html), give the connection exclusively to
`sctp_association`. Spawn `run()` once in a task group. `open(label, protocol)` waits for the peer's
[DCEP](https://www.rfc-editor.org/rfc/rfc8832.html) acknowledgement. `accept()` returns a peer-opened
channel or `std::nullopt` at shutdown. Check `id()`, `label()`, `protocol()` and `options()` on the result.

`open(label, protocol, options)` accepts `data_channel_options`. Ordering and reliability are independent.

| Field | Default | Meaning |
|:--|:--|:--|
| `ordered` | `true` | With `false`, a complete message can overtake missing data on the same stream |
| `max_retransmits` | unset | Retry budget per fragment, zero allows just the initial send |
| `max_packet_lifetime` | unset | Lifetime in milliseconds from queue admission, including time waiting for the send window |

Leaving both limits unset selects reliable delivery. Set at most one. A limit requires negotiated
[PR-SCTP](https://www.rfc-editor.org/rfc/rfc3758.html). Abandonment applies to the whole message.
Control messages use reliable delivery. An accepted send means the message was queued. Use an application
acknowledgement to confirm delivery.

`send_text` accepts UTF-8 and `send_binary` accepts bytes. Both wait for queue space. `receive()` returns
an optional `channel_message` holding `std::string` or `std::vector<std::byte>`. Empty values preserve
their type. Closure is `std::nullopt` after draining. Check `max_send_size()` before queuing.
`stats()` returns `sctp_stats` with DATA counts, retransmissions, queue sizes, open channels, negotiated
partial reliability, abandoned messages and FORWARD TSN counts in each direction.

The association buffers up to 512 KiB of outbound DATA across at most 1,024 chunks.
The receive window starts at 512 KiB and accounts for queued messages. When the peer runs out of
space, [window probes](https://www.rfc-editor.org/rfc/rfc9260.html#section-6.1) back off to at most 60 s.
A peer that keeps acknowledging probes can pause reads without triggering a disconnect. Delivery
limits still apply. Bound sends with a deadline if waiting indefinitely is unacceptable.

## Errors, threads and lifetime

Use a single owning context. Keep inputs alive while awaiting sends. Keep each borrowed transport at a
stable address until every dependent task exits. Close channels to wait for bidirectional stream reset.
Then call `sctp_association::stop`, join its pump, close DTLS, call `udp_session::shutdown` and join ICE.
Stopping discards pending writes and incomplete messages. Accepted handles can drain completed messages.
Observe exceptions from both pumps. Bound operations with a deadline if the peer might stop responding.

Invalid descriptions or delivery options throw `std::invalid_argument`. Oversized sends throw
`std::length_error` before queueing. Unnegotiated partial reliability reports `std::errc::not_supported`.
I/O, cancellation and protocol failures propagate through the awaiting task. Discard a failed handshake.

## Limits and defaults

64 distinct UDP candidates per remote generation, 1.5 s mDNS timeout and 10 s DTLS handshake timeout.
A DTLS application datagram can hold 1163 bytes. SCTP supports up to 128 streams, 4096 receive fragments,
1024 queued send chunks and 512 KiB budgets per direction. The default SDP message limit is 65536 bytes.
Each direction is capped at 256 KiB even if the corresponding SDP advertises zero (unlimited).
