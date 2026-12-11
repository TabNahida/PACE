# CONNECT-IP

[简体中文](connect-ip.zh.md) · [Proxy reference](README.md) · [TUN devices](../../guides/tun-devices.md)

## Overview

CONNECT-IP ([RFC 9484](https://www.rfc-editor.org/rfc/rfc9484)) proxies IP packets over HTTP: the client asks a
proxy for an IP tunnel with an extended CONNECT (`:protocol` `connect-ip`, HTTP/2 and HTTP/3) or an HTTP/1.1 Upgrade
(`Upgrade: connect-ip`), and the two ends then exchange whole IP packets in HTTP Datagrams with Context ID 0, over
QUIC DATAGRAM frames on HTTP/3 and in DATAGRAM capsules on HTTP/2 and HTTP/1.1. Capsules on the request stream assign
addresses (`ADDRESS_ASSIGN`), ask for them (`ADDRESS_REQUEST`) and advertise the routes each end can reach
(`ROUTE_ADVERTISEMENT`).

| Header | Contents |
|:--|:--|
| `<pace/proxy/ip.hpp>` | `ip_tunnel`, `ip_prefix`, `ip_route`, `ip_assignment`, `ip_address_request`, `ip_scope`, `ip_send_result` |
| `<pace/proxy/connect_ip.hpp>` | The proxy: `connect_ip`, `connect_ip_options`, `connect_ip_template`, `default_connect_ip_template`, `ip_access_request` |
| `<pace/proxy/chain.hpp>` | The client: `chain::connect_ip`, `chain::connect_ip_path` |

Both are part of the proxy module (`proxy = true`); HTTP/3 needs `http3 = true`, HTTP/2 `http2 = true` and
`tls = true`. PACE does not create network interfaces: the application moves packets between an `ip_tunnel` and a
TUN device, a user-space network stack or anything else (see [TUN devices](../../guides/tun-devices.md)).

## Tunnels

`ip_tunnel` is the same type on both ends.

| Member | Meaning |
|:--|:--|
| `send(packet)` | Sends one IPv4 or IPv6 packet; returns an `ip_send_result` |
| `receive()` | The next valid packet from the peer, or empty at the end of the tunnel |
| `wait_for_configuration()` | Waits until the peer next sends `ADDRESS_ASSIGN`, `ADDRESS_REQUEST` or `ROUTE_ADVERTISEMENT` |
| `assign(addresses)` | `ADDRESS_ASSIGN`: the addresses of the peer, replacing earlier ones |
| `request_addresses(requests)` | `ADDRESS_REQUEST`: nonzero IDs up to 2^62 - 1, each used once per tunnel |
| `advertise(routes)` | `ROUTE_ADVERTISEMENT`: sorted as section 4.7.3 requires; overlapping ranges throw |
| `local_addresses()`, `peer_addresses()` | Assigned to this end by the peer; assigned by this end to the peer |
| `routes()`, `advertised_routes()` | Advertised by the peer; advertised by this end |
| `take_address_requests()` | The peer's requests since the last call; answer them with `assign()` |
| `scope()`, `user()` | The request's `{target}` and `{ipproto}`; on a proxy, the authenticated identity |
| `max_packet_size()`, `dropped_incoming()`, `rejected_incoming()` | Packet limit now; packets dropped because 16 waited; packets refused by the checks |
| `is_open()`, `context()`, `close()` | State; context; abortive end |

`ip_send_result` is `sent` (handed to the transport), `dropped` (the QUIC send queue was full), `rejected` (malformed,
or outside the assignments, routes and scope) or `too_big` (above `max_packet_size()`; a router answers its sender
with ICMP Packet Too Big). `ip_prefix::parse("192.0.2.0/24")` reads a prefix (address bits beyond the length must be
zero); `ip_route::from_prefix(prefix, protocol)` makes the range a prefix covers.

### Packet checks

RFC 9484 leaves the checks to local policy (sections 7.2 and 11). A client trusts its proxy's assignments and routes.
A proxy checks its client's packets only against what the proxy itself assigned and advertised: the client's own
`ROUTE_ADVERTISEMENT` and `ADDRESS_ASSIGN` are reported by `routes()` and `local_addresses()` but count in the checks
only when `connect_ip_options::approve_client_routes` or `approve_client_addresses` approves them (a site-to-site
client). Otherwise a client could assign itself `0.0.0.0/0` and send from any address to anywhere.

| Direction | Source | Destination | Protocol |
|:--|:--|:--|:--|
| Proxy, from the client | In an address the proxy assigned to the client, or in an approved client route | In a route the proxy advertised, or in an approved address the client assigned to the proxy | The route's protocol, if it has one; the scope's `{ipproto}`; destination inside `{target}` |
| Proxy, to the client (`send`) | In a route the proxy advertised, or in an approved address the client assigned to the proxy | In an address the proxy assigned to the client, or in an approved client route | The same, with the source inside `{target}` |
| Client, from the proxy | In an address the client assigned to the proxy, or in a route the proxy advertised | In an address the proxy assigned to the client, or in a route the client advertised | The route's protocol, if it has one |
| Client, to the proxy (`send`) | In an address the proxy assigned to the client, or in a route the client advertised | In an address the client assigned to the proxy, or in a route the proxy advertised | The same |

An `ADDRESS_ASSIGN` entry with a nonzero Request ID that answers none of this end's requests is ignored (section
4.7.1 says the ID is zero for an unprompted assignment).

ICMP is allowed whatever the protocol. Malformed packets (wrong IPv4 header checksum, length fields that do not match
the datagram, truncated IPv6 extension headers) are dropped. A packet from the peer that fails a check is dropped and
counted, and the peer gets an ICMP Destination Unreachable from an address of this end (section 7.2.1): source not
allowed (ICMPv6 code 5, ICMPv4 code 13), no route (code 0) or outside the scope (ICMPv6 code 1, ICMPv4 code 13). At
most ten ICMP errors a second are sent, and none for an ICMP error, a later fragment or a multicast or unspecified
source. Datagrams with another Context ID are ignored (no other context is registered). Hop limits and TTLs are left
to the application, which is the router.

A malformed capsule ends the tunnel: a truncated entry, a version other than 4 or 6, a prefix longer than the address
or with host bits set, an `ADDRESS_REQUEST` without entries or with an ID of 0 or used before, routes out of order or
overlapping, or more than 256 entries. On HTTP/3 the request stream is reset with `H3_MESSAGE_ERROR`. `receive()` and
`wait_for_configuration()` then throw `http::protocol_error`, at that call and every later one, even when the
connection read the capsule before the call, and packets not yet received are dropped; `send()`, `assign()`,
`request_addresses()` and `advertise()` throw `std::system_error(connection_aborted)` as at any end of the tunnel. On
an HTTP/3 proxy the stream reset also cancels the handler, so its calls throw `operation_canceled` instead; wrap them
in `pace::shield` to see the cause. A tunnel that ends right after the proxy's 2xx response, by a malformed capsule, a
reset or the end of the stream, is still returned by `chain::connect_ip`, over every HTTP version, and its calls report
the end.

### MTU

Over QUIC DATAGRAM frames the tunnel must carry 1280-byte packets, the IPv6 minimum link MTU (section 7.2). A client
tunnel waits, within `chain::handshake.request_timeout`, for path MTU discovery to make room for them, and fails with
`std::system_error(message_size)` when the path cannot. A proxy whose QUIC connection cannot carry them closes the
tunnel. Over HTTP/2 and HTTP/1.1 capsules carry packets of any size.

## Proxy

`connect_ip(options)` returns a streaming handler for HTTP/1.1, HTTP/2 and HTTP/3; mount it on the template's literal
prefix (`/.well-known/masque/ip` for the default). Each request goes through these checks:

| Check | Failure |
|:--|:--|
| `GET` with `Upgrade: connect-ip` (HTTP/1.1) or `CONNECT` with `:protocol` `connect-ip`; no content; the path matches `uri` with a valid `{target}` and `{ipproto}` | 400 |
| `authenticate`, when set, returns an identity | 407 with `Proxy-Authenticate` |
| `authorize(ip_access_request{peer, user, scope})`; empty `authorize` allows authenticated callers and denies everything without `authenticate` | 403 |
| Fewer than `max_sessions` tunnels in every copy of the handler | 503 |
| A DNS name target resolves within `setup_timeout` | 502 with `Proxy-Status: PACE; error=dns_error` |

It then answers 200 (101 on HTTP/1.1) and runs `handle(tunnel)`. The tunnel ends when `handle` returns, when the
client ends the stream, or after `idle_timeout` without packets in either direction.

| `connect_ip_options` field | Default | Meaning |
|:--|:--|:--|
| `uri` | `connect_ip_template{}` | The URI template |
| `handle` | required | `task<void>(ip_tunnel&)` |
| `idle_timeout` | 120 s | Tunnel idle limit |
| `setup_timeout` | 30 s | DNS resolution of a name target |
| `max_sessions` | 256 | Concurrent tunnels |
| `authorize` | empty | `policy_callback<bool(const ip_access_request&)>` |
| `authenticate` | empty | `policy_callback<std::optional<std::string>(const http::request&)>` |
| `approve_client_routes` | empty (never) | `bool(const std::vector<ip_route>&)`: whether the client's routes count in the packet checks |
| `approve_client_addresses` | empty (never) | `bool(const std::vector<ip_assignment>&)`: whether addresses the client assigns to the proxy count |

This handler gives the client one address, routes a prefix through the proxy and moves packets to and from a TUN
device that the application owns (here a type with `read()` and `write()`). The address and route lists are built
as locals: MSVC fails with C4737 when a braced list is built inside a `co_await` expression of a coroutine lambda.

<!-- snippet: connect-ip-tun -->
```cpp
proxy::connect_ip_options options;
// Deny by default: only callers with the expected credentials get a tunnel.
options.authenticate = [](const http::request& request) -> std::optional<std::string>
{
    if (request.header("Proxy-Authorization") != "Basic dnBuOnNlY3JldA==")
    {
        return std::nullopt;
    }
    return "vpn-user";
};
options.handle = [&tun](proxy::ip_tunnel& tunnel) -> task<void>
{
    // Give the client one address and route a prefix through this proxy.
    std::vector<proxy::ip_assignment> addresses{{0, *proxy::ip_prefix::parse("192.0.2.2")}};
    std::vector<proxy::ip_route> advertised{
        proxy::ip_route::from_prefix(*proxy::ip_prefix::parse("198.51.100.0/24"))
    };
    co_await tunnel.assign(std::move(addresses));
    co_await tunnel.advertise(std::move(advertised));
    // Move packets between the tunnel and the TUN device until either side ends.
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    while (auto packet = co_await tunnel.receive())
                    {
                        co_await tun.write(*packet);
                    }
                    group.cancel();
                }
            );
            for (;;)
            {
                const auto packet = co_await tun.read();
                (void)co_await tunnel.send(packet);
            }
        }
    );
};
```

The proxy itself creates no interface and sends nothing to the network: `handle` decides where packets go, which
addresses it hands out and which prefixes it advertises.

## Client

`chain::connect_ip(scope, options)` opens a tunnel through the chain's final `https://` hop (HTTP/2 or HTTP/1.1, as
ALPN selects; earlier TCP hops allowed) or a single `masque://` hop (HTTP/3), like `chain::associate(target)` for
CONNECT-UDP. Userinfo in the proxy URL sends Basic `Proxy-Authorization`; `chain::quic_trust` and
`chain::quic_transport` configure the MASQUE connection, and `chain::connect_ip_path` the template.

```cpp
pace::proxy::chain route({"masque://vpn:secret@vpn.example:443"});
auto tunnel = co_await route.connect_ip({.target = "198.51.100.0/24", .protocol = 17});
while (tunnel.local_addresses().empty() || tunnel.routes().empty())
{
    co_await tunnel.wait_for_configuration();
}
// Configure the TUN device with tunnel.local_addresses() and tunnel.routes(), then move packets as the proxy does.
```

A status other than 2xx throws `std::system_error(reply::denied)` whose message names the status.

## URI templates

`connect_ip_template` handles the path and query of a template with the variables `{target}` and `{ipproto}`, each
optional; `default_connect_ip_template` is `/.well-known/masque/ip/{target}/{ipproto}/`. `{target}` is `*`, a DNS
name or an IP address or prefix, with `:` and `/` percent-encoded (`2001%3Adb8%3A%3A%2F32`); IPv6 zone identifiers
are refused. `{ipproto}` is `*` or 0 to 255. `expand(scope)` builds a path and `parse(path)` returns the scope or
nothing. With both variables the template needs a separator that an expanded value never contains (such as `/`). A
template without variables (`/vpn`) accepts only the scope `*`/`*`, which is what clients such as connect-ip-go send.

## Interoperability

`tests/interop/connect_ip_peers.py` runs a tunnel in both directions between PACE and
[connect-ip-go](https://github.com/quic-go/connect-ip-go) v0.8.0: address assignment, route advertisement and a
reflected packet, over HTTP/3. connect-ip-go supports only templates without variables, and it decrements the TTL
of packets it forwards into a tunnel.
