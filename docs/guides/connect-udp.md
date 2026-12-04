# Proxy UDP with CONNECT-UDP

[简体中文](connect-udp.zh.md) · [Guides](README.md)

Enable `proxy = true` in the PACE package. Use `http3 = true` for a `masque://` hop, or enable `tls = true`
and `http2 = true` for an `https://` hop that selects HTTP/2 by ALPN. An HTTP/1.1 proxy uses Upgrade and the
Capsule Protocol and sends the proxy URI as an absolute-form request target. Enable `http1 = true` to
serve that version with PACE.

```lua
add_requires("pace", {configs = {proxy = true, http3 = true}})
add_packages("pace")
```

## Send to a target

Pass the target when opening the association. CONNECT-UDP binds it for the lifetime of the association.

```cpp
pace::proxy::chain route({"masque://proxy.example:443"});
const pace::proxy::address target{"192.0.2.53", 53};
auto udp = co_await route.associate(target);
co_await udp.send_to(pace::as_bytes(query), target);
auto reply = co_await udp.receive_from();
```

Run these calls on the owning `io_context`. `max_payload_size()` gives the outbound UDP payload limit, which
can change with the QUIC path. HTTP/3 uses QUIC DATAGRAM when both peers enable it, with capsules otherwise.
`uses_quic_datagrams()` reports the transport. A full send queue can drop a datagram.

The default request path is `/.well-known/masque/udp/{target_host}/{target_port}/`. Set `route.connect_udp_path`
to use a different path and optional query with the two RFC 6570 simple variables. For example,
`/relay/{target_host,target_port}` expands to `/relay/192.0.2.53,53`. PACE percent-encodes IPv6 colons
and accepts ports with leading zeros. User information in the proxy URL provides Basic proxy credentials. HTTPS and MASQUE verify the proxy
certificate using system trust by default. Set `route.trust` for HTTPS or `route.quic_trust` for MASQUE to use
application trust. For MASQUE, supply a `tls::config` with ALPN `h3`. Keep both borrowed configurations alive
while the route is in use. Set `route.quic_transport` to tune the outer MASQUE connection.

To use your DNS resolver through the route, set `dns::resolver_options::servers` to an explicit numeric DNS endpoint
and `dns::resolver_options::upstream = proxy::udp_dns_transport(route)`. For an HTTP/3 origin, pass `.proxy = &route`
in the `http3::client_options` of the URL call. Pass the origin's TLS configuration and, if needed, set
`http3::client_options::transport` or `pool_options::http3_transport` for its QUIC settings. The outer MASQUE hop supports IPv4 and IPv6.

The tunnel must carry a 1,200-byte inner UDP payload in each direction. When outer QUIC DATAGRAM capacity
depends on path MTU discovery, PACE waits for transport events within the proxy request budget
(`route.handshake.request_timeout`, 10 seconds by default). A peer limit below the required size gives `message_size`.
Exhausting the request budget gives `timed_out`.

The first larger outer probe targets a 1,252-byte UDP payload. This fits an IP MTU of 1,280 bytes on IPv4
or 1,300 bytes on IPv6 with basic headers. An IPv6 path limited to 1,280 bytes leaves only 1,232 UDP payload
bytes, which is below PACE's conservative budget for 1,200 bytes of inner payload plus QUIC DATAGRAM and
CONNECT-UDP framing. HTTP Datagram capsules can carry an inner QUIC packet on such paths.

## Serve a UDP proxy

Mount the handler on the template's fixed path prefix. The same handler works with the HTTP/1.1, HTTP/2 and
HTTP/3 servers.

```cpp
pace::proxy::connect_udp_options options;
options.authorize = [](const pace::proxy::access_request& request)
{
    return pace::proxy::access_decision{
        .allow = request.target.host == "192.0.2.53" && request.target.port == 53
    };
};
pace::http::router routes;
routes.mount("/.well-known/masque/udp", pace::proxy::connect_udp(std::move(options)));
```

`authorize` sees the requested target with numeric addresses normalized, the client address when available, and
the user. `authenticate` can verify the request's credentials and supply the user. The proxy checks candidate
numeric destinations with `authorize_endpoint`, or calls `authorize` again when that callback is unset.

The handler binds one UDP socket per session and accepts up to 256 sessions by default. After two minutes of
inactivity it closes the session and releases the HTTP stream, even if the client has left its request side open.
Copies of the handler share the session limit. See the [proxy reference](../reference/proxy/README.md).
