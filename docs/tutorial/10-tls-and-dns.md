# 10. TLS and DNS

[中文](10-tls-and-dns.zh.md) · [Learning path](README.md) · [Previous: orderly shutdown](09-graceful-shutdown.md)

A network address tells you where to connect. A TLS peer name tells you which identity to verify. Keep the two
apart: a resolved IP address does not replace the original hostname.

Both modules are optional. Enable them in the `hello` project's `xmake.lua` before you start, then configure again;
xmake downloads OpenSSL the first time:

```lua
add_requires("pace", {configs = {dns = true, tls = true}})
```

## Start with deterministic resolution

Save this complete program as `resolve.cpp`, and add a `resolve` target with `add_packages("pace")`:

<!-- program: examples/tutorials/10_resolve.cpp -->
```cpp
#include <pace/dns.hpp>
#include <pace/runtime.hpp>

#include <iostream>

int main()
{
    try
    {
        pace::run(
            []() -> pace::task<void>
            {
                const auto result = co_await pace::dns::async_resolve("127.0.0.1");
                for (const auto& address : result.addresses)
                {
                    std::cout << address.text << '\n';
                }
            }
        );
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

Expect `127.0.0.1`. A numeric name resolves without asking a name server. Now replace it with your service's
hostname. The result can contain IPv4 and IPv6 addresses: choose one and build your TCP endpoint from it and the
service port. Resolving neither connects nor tries the addresses for you. `dns::async_resolve` owns its resolver until it
completes, and gives up after five seconds by default.

The companion `xmake run tutorial_dns` resolves `127.0.0.1` and prints each address with its family;
`xmake run tutorial_dns example.com` resolves a real name and needs working external DNS. Configure the PACE checkout
with `--dns=y --examples=y` first.

## Configure trust before opening a TLS stream

The `tls` config brings TLS, and HTTPS in the HTTP/1 clients and servers. For local practice, use the public test
CA and localhost certificate in a PACE checkout, such as the one from chapter 1:

<!-- snippet: tutorial-tls-config -->
```cpp
pace::tls::config server_config, client_config;
pace::tls::use_certificate_chain(server_config, "tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
pace::tls::load_verify_file(client_config, "tests/certs/ca.pem");
server_config.alpn = {"pace-demo"};
client_config.alpn = {"pace-demo"};
```

`load_verify_file` makes the client trust that CA and nothing else; a configuration left without trust settings
verifies against the system roots. These paths are relative to the PACE checkout. `xmake run` starts a program in its build directory, so run it with
`xmake run -w <PACE checkout> <target>` from the `hello` directory, or use absolute paths. In
deployment, use your own certificate chain, key and trust roots. Do not turn verification off to make the example
connect. Configure the settings before constructing the stream. The stream copies them. If an asynchronous call borrows
the configuration, keep it alive until the call completes.

## Upgrade the TCP connection task

In the per-connection coroutine of a TCP server, replace the plain stream with a TLS stream:

<!-- snippet: tutorial-tls-accept -->
```cpp
auto connection = co_await pace::tls::accept(std::move(accepted_tcp_stream), server_config);
co_await pace::write(connection, "Hello over verified TLS!\n");
co_await connection.close_gracefully();
```

On the client, name the identity the handshake must verify:

<!-- snippet: tutorial-tls-connect -->
```cpp
auto connection = co_await pace::tls::connect(endpoint, "localhost", {.tls = &client_config});
auto message = co_await pace::read_exact(connection, 25);
std::cout << pace::as_string_view(message);
co_await connection.close_gracefully();
```

Both calls return only after a successful handshake. `pace::read_exact` and `pace::write` work on TLS streams just as
on TCP; the greeting here is exactly 25 bytes. The endpoint can be `127.0.0.1` while the certificate is checked for
`localhost`. For a real host, keep the hostname you resolved as the peer name. TLS ends a stream with an
authenticated close notification: a bare TCP end of stream is not a successful end of a TLS message.

To let clients authenticate when they have a certificate, set
`server_config.client_auth = pace::tls::client_authentication::request` and put the CA that issued the client
certificates into `server_config.trust`; a server that asks for certificates without a way to verify them throws
`std::invalid_argument`. A client can set `client_config.identity` or use `use_certificate_chain(client_config, chain, key)`.
After accepting the TLS stream, check `connection.peer_verified()` before granting access that requires a client
identity.
[Client certificates](../reference/tls/README.md#client-certificates)

## Run both sides and then try a failure

From the PACE checkout:

```sh
xmake f -m release --tls=y --dns=y --examples=y -y
xmake -y tutorial_tls tutorial_dns
xmake run tutorial_tls
xmake run tutorial_dns
```

The companion [`tutorial_tls.cpp`](../../examples/tutorial_tls.cpp) keeps both configurations and the listener
outside the tasks, checks the negotiated ALPN protocol, reads the whole greeting, confirms that the peer's close
notification follows it, and waits for both peers to shut down before stopping. It prints
`Hello over verified TLS!`. In your own copy, change the expected peer name to an unrelated host and check that the
handshake fails. Do not turn verification off to hide that failure.

For a service with a publicly trusted certificate and no custom ALPN, the client needs no configuration:
`co_await pace::tls::connect(endpoint, hostname)` verifies with the platform trust roots (see
[chapter 2](02-http-client.md) if that store is empty). Keep the original DNS
hostname as the name to verify. For a single lookup outside a running context, use
the blocking `auto result = pace::dns::resolve("127.0.0.1");`.

For HTTP, give the HTTPS overloads a client configuration that loads your CA, for example `pace::http1::get(trust, url)`
from [chapter 2](02-http-client.md); leave out the `pace-demo` ALPN, which only these two peers agree on. The HTTPS
server is in
[HTTP recipes](../guides/http-recipes.md). The [DNS reference](../reference/dns/README.md) and the
[TLS reference](../reference/tls/README.md) describe timeouts, trust, SNI and ownership;
[protocol tuning](../guides/protocol-tuning.md) covers reusing configurations and choosing ALPN.

## Send DNS queries over TLS

Enable `{dns = true, tls = true}` in `add_requires`; the package then includes the encrypted DNS
transports. In a task running
on an `io_context`, construct and reuse a resolver. Replace the example address and name with those provided by
your DNS operator.

<!-- snippet: tutorial-dns-over-tls -->
```cpp
pace::dns::resolver resolver(
    pace::this_context(),
    {.servers = {"192.0.2.53"}, .upstream = pace::dns::dns_over_tls("resolver.example")}
);
auto result = co_await resolver.resolve("service.example.", pace::dns::family::ipv4);
```

The resolver connects at the numeric address on port 853 and verifies the certificate for `resolver.example`
with native TLS. For a private CA, pass a `pace::tls::config` with its `trust` field set as the second argument.
Keep the same resolver for subsequent queries so they can reuse the TLS connection.
The example uses strict privacy. The DNS reference also describes the explicit opportunistic profile.
[DNS over TLS reference](../reference/dns/README.md#dns-over-tls)

For DNS over HTTPS, enable `http2 = true, tls = true` and replace the upstream with
`pace::dns::dns_over_https("https://resolver.example/dns-query{?dns}")`. Keep the numeric bootstrap address
if your operator supplied one. With no addresses in `servers`, the first query resolves the HTTPS hostname in
the background within the caller's deadline. Add `http3 = true` to try both encrypted transports.
[DNS over HTTPS reference](../reference/dns/README.md#dns-over-https)

Next: [11. WebSocket](11-websocket.md)
