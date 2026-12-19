# 19. Run a gateway with paced

[中文](19-paced.zh.md) · [Learning path](README.md) · [Resource profiles](18-resource-profiles.md)

This chapter uses one TOML file to serve a directory, forward an API request and inspect the result.
Use a shell at the root of a PACE 1.3.0 checkout. The commands bind only to loopback. If you have the
standalone executable, skip the two build commands and replace `xmake run -w . paced` with its path.

```sh
xmake f -c -m release --paced=y --http1=y --tls=n --tests=n -y
xmake build paced
mkdir -p build/lesson19/public
printf 'hello from paced\n' > build/lesson19/public/index.html
```

Save the following as `build/lesson19/pace.toml`. Listener settings go above the first table. Paths are
relative to the configuration file. Keep the access log outside the public directory.

```toml
listen = "127.0.0.1:8080"
workers = 1
drain_timeout_ms = 5000

[observability]
listen = "127.0.0.1:9090"
access_log = "access.jsonl"

[[site]]
hosts = ["localhost"]

[[site.files]]
prefix = "/"
directory = "public"

[[site.proxy]]
prefix = "/api"
strip_prefix = true
upstreams = ["http://127.0.0.1:9001"]
```

## Check before listening

Run these commands in the first terminal. `check` validates the paths and settings without opening a port.
A port conflict can still cause `run` to fail. To test the difference, temporarily misspell `workers` and
repeat `check`. Correct it before starting the server.

```sh
xmake run -w . paced check -c build/lesson19/pace.toml
xmake run -w . paced run -c build/lesson19/pace.toml
```

In a second terminal start a local origin in the same checkout.

```sh
python3 -m http.server 9001 --bind 127.0.0.1 --directory build/lesson19/public
```

## Verify the two paths

Use a third terminal. The first two responses should both say `hello from paced`. Only the second request
reaches Python. Its log should show `/index.html?q=1` because the longer `/api` route wins and strips its
prefix. The third request selects no site and returns 404. The health check prints `ok`.

```sh
curl -fsS -H 'Host: localhost' http://127.0.0.1:8080/
curl -fsS -H 'Host: localhost' 'http://127.0.0.1:8080/api/index.html?q=1'
curl -sS -o /dev/null -w '%{http_code}\n' -H 'Host: other.invalid' http://127.0.0.1:8080/
curl -fsS http://127.0.0.1:9090/healthz
curl -fsS http://127.0.0.1:9090/metrics | grep '^paced_' | head
```

Stop Python with Ctrl-C and repeat the first two requests. The static path still works. The proxy request
fails, and the admin listener still reports that the process is serving. Keep the admin listener on
loopback. It has no authentication and its health check does not probe upstreams.

Stop `paced` with Ctrl-C and inspect `build/lesson19/access.jsonl`. Access logging is asynchronous, so
inspect the flushed file after shutdown. Increase `workers` only after budgeting per-worker upstream pools.
For HTTPS, HTTP/2, HTTP/3, certificate reloads and service installation see the
[configuration manual](../../apps/paced/README.md).

Next, [connect two peers and a browser](20-peers.md).
