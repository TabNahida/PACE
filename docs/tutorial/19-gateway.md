# 19. Run a gateway on a named site

[中文](19-gateway.zh.md) · [Learning path](README.md) · [Resource profiles](18-resource-profiles.md)

A `localhost` site can serve files, proxy an API and report its own health on a single listener.
We will test which requests reach the origin, what happens when the origin stops and how to count
accepted connections.

## Configure the site

Use the `hello` project from [chapter 1](01-install-and-first-program.md) with the default HTTP/1.1
support. Replace `main.cpp` with this program.

<!-- program: examples/tutorials/19_gateway.cpp -->
```cpp
#include <pace/http/app.hpp>

#include <iostream>
#include <memory>

int main()
{
    pace::http::app app;
    auto counters = std::make_shared<pace::gateway::observer>();
    app.observe(counters);
    auto& site = app.site({"localhost"});
    site.get("/healthz", [] { return pace::http::text("ok\n"); });
    site.mount("/files", "public");
    site.proxy("/api", "http://127.0.0.1:9001");
    app.listen({"127.0.0.1", 8080});
    app.run();
    std::cout << "Accepted connections: " << counters->connections.accepted.load() << '\n';
}
```

In the project directory, create two different pages. Start the server with `-w .` so it can find `public`.
The [mount and proxy rules](14-gateway.md) apply only to the named site. Both servers use loopback.

```sh
mkdir -p public origin
printf 'static page\n' > public/index.html
printf 'origin page\n' > origin/index.html
xmake f -c -m release -y
xmake build hello
xmake run -w . hello
```

In a second terminal in the same directory, start a Python origin.

```sh
python3 -m http.server 9001 --bind 127.0.0.1 --directory origin
```

## Verify routing

In a third terminal run the four requests below.

```sh
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/files/index.html
curl -fsS -H 'Host: localhost' 'http://127.0.0.1:8080/api/index.html?q=1'
curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: other.invalid' http://127.0.0.1:8080/files/index.html
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/healthz
```

Expect `static page`, `origin page`, `404` and `ok`. Python should log only `/index.html?q=1`.
The proxy removes the `/api` prefix by default and keeps the query. The unknown host falls back
to the empty default site.

Stop Python with Ctrl-C and repeat the requests. Proxying fails while static files and `/healthz`
still work. This health check only tests the gateway. Stop the gateway with Ctrl-C to see the
[observer](../reference/gateway/README.md) count. One accepted connection can carry multiple requests.

## Migrating from paced

The development tree removes the `paced` executable and its toml++ dependency. Follow the
[1.5 migration guide](../migration/1.4-to-1.5.md#migrate-a-paced-deployment) to update build scripts.
The C++ gateway APIs stay in PACE. This example defines routes in code. It does not load TOML
or provide the former admin listener or access log.

For an existing deployment, keep the matching binary and configuration together. Refer to the
[v1.4.1 manual and service files](https://github.com/TabNahida/PACE/tree/v1.4.1/apps/paced)
and track [the handoff to PACEND](https://github.com/TabNahida/PACEND/issues/1) before switching.
Check configuration compatibility and test routing, logging and shutdown before replacing the service.

Next, [connect two peers and a browser](20-peers.md).
