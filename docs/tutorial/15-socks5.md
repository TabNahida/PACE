# 15. Use and run a SOCKS5 proxy

[中文](15-socks5.zh.md) · [Learning path](README.md) · [Previous: static files and a reverse proxy](14-gateway.md)

Enable the proxy and HTTP/1 package configs for this example.

```lua
add_requires("pace", {configs = {proxy = true, http1 = true}})
target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

## Start a local listener

With the default `no_auth` policy and no authorization callback, `serve` requires a loopback listener.
To accept clients on another interface, configure authorization or require authentication. Set
`allow_open_relay = true` only when you intend to provide an unrestricted relay.

This server accepts connections on loopback and permits CONNECT only to a local HTTP service on port 8080.
The access callback sees the authenticated username when an authentication policy is supplied. A
default-constructed `access_decision` denies, so the callback states each grant with `.allow`. It may also be a
coroutine returning `pace::task<pace::proxy::access_decision>` when the decision needs I/O.

<!-- program: examples/tutorials/15_socks5_server.cpp -->
```cpp
#include <pace/proxy.hpp>

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 1080});
            pace::proxy::server_options options;
            options.authorize = [](const pace::proxy::access_request& req)
            {
                return pace::proxy::access_decision{
                    .allow = req.cmd == pace::proxy::command::connect
                             && req.target == pace::proxy::address{"127.0.0.1", 8080}
                };
            };
            co_await pace::proxy::serve(listener, std::move(options));
        }
    );
}
```

The server answers only CONNECT unless you enable more commands: BIND and UDP ASSOCIATE open sockets on the
server, so list them in `options.allowed_commands` when clients need them.

When accepting hostnames, check the requested name in `authorize` and the numeric destination in
`authorize_endpoint`. For example, you can allow a service name in the first callback and allow its subnet
in the second. The numeric check runs after any rewrite and DNS resolution. Without a separate endpoint
callback, `authorize` also checks each numeric endpoint.

Set `options.bytes_per_second` to apply a shared limit to both directions across a user's connections. On the
listener above, all clients share one budget. TCP relays wait for their turn, with the backlog bounded by
`options.max_connections`.

## Fetch through the proxy

Run an HTTP service on loopback port 8080. In a second program, name a proxy chain `route` and give it to the HTTP
client in its options; every connection the client opens then goes through the chain. A second URL in the chain would select another proxy
reached through the first.

<!-- program: examples/tutorials/15_socks5_client.cpp -->
```cpp
#include <pace/http_client.hpp>
#include <pace/proxy.hpp>

int main()
{
    return pace::run(
        [](pace::io_context& io) -> pace::task<int>
        {
            pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
            pace::http::client client(io, {.proxy = route});
            auto response = co_await client.get("http://127.0.0.1:8080/");
            co_return response.status == 200 ? 0 : 1;
        }
    );
}
```

For a hostname, choose `socks5h://` to resolve it at the proxy or `socks5://` to resolve it on the client.
The server above restricts the target to a numeric loopback address. To receive a stream for another protocol,
use `co_await pace::tcp::connect(host, port, {.proxy = route})` in a coroutine. For BIND, UDP and Kerberos,
see the [proxy reference](../reference/proxy/README.md).

## Declare a UDP client endpoint

Bind the UDP socket before sending UDP ASSOCIATE, then move that socket into the association.
This example uses the same loopback proxy address with a server whose `allowed_commands` include
`pace::proxy::command::udp_associate`.

<!-- snippet: tutorial-socks5-udp -->
```cpp
pace::udp::socket socket(pace::this_context(), {"127.0.0.1", 0});
auto local = socket.local_endpoint();
auto control = co_await pace::proxy::open(
    {"127.0.0.1", 1080},
    pace::proxy::command::udp_associate,
    {local.address, local.port}
);
auto association = co_await pace::proxy::udp_association::attach(std::move(control), std::move(socket));
```

When the proxy sees a translated source port, use the wildcard request `{}` with
`udp_association::attach(connection)`. The proxy learns the source port after forwarding the first authorized
datagram.

For a Kerberos-protected UDP association on Windows, use an AES Kerberos service ticket. SSPI authenticates
each RFC 4121 wrap token. PACE tracks its sequence number to reject replays and accept reordered datagrams.

Next: [16. An edge gateway](16-edge-gateway.md)
