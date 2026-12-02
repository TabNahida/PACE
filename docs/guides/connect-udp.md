# Proxy UDP with CONNECT-UDP

[简体中文](connect-udp.zh.md) · [Guides](README.md)

Enable `proxy = true` in the PACE package. Use `http3 = true` for a `masque://` hop, or enable `tls = true`
and `http2 = true` for an `https://` hop that selects HTTP/2 by ALPN. An HTTP/1.1 proxy uses Upgrade and the
Capsule Protocol. Enable `http1 = true` to serve that version with PACE.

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
to use a different path and optional query with the two RFC 6570 simple variables. PACE percent-encodes IPv6
colons. User information in the proxy URL provides Basic proxy credentials. HTTPS and MASQUE verify the proxy
certificate using system trust by default. Set `route.trust` for HTTPS or `route.quic_trust` for MASQUE to use
application trust. Keep those trust contexts alive while the route is in use.

To use your DNS resolver through the route, set `dns::options::servers` to an explicit numeric DNS endpoint
and `dns::options::upstream = proxy::udp_dns_transport(route)`. For an HTTP/3 origin, pass `.proxy = &route`
in the HTTP/3 URL options and keep the origin's QUIC trust configuration separate. The tunnel must carry at
least 1,200 bytes per UDP payload before starting the inner QUIC handshake.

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

`authorize` sees the requested target, client address when available, and user. `authenticate` can verify the
request's credentials and supply the user. If authorization allows hostnames, use `authorize_endpoint` to
validate the numeric destination after DNS resolution. The handler binds one UDP socket per session, accepts up
to 256 sessions by default, and closes sessions after two minutes of inactivity. Copies of the handler share the
session limit. See the [proxy reference](../reference/proxy/README.md).
