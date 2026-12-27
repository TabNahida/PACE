"""Process tests. Run python3 tests/gateway/paced.py PATH_TO_PACED [--tls] [--http2] [--http3] [--aioquic] [--curl PATH]."""
import argparse
import concurrent.futures
import contextlib
import hashlib
import http.client
import http.server
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

CERTS = Path(__file__).resolve().parents[1] / "certs"


class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def handle(self):
        with contextlib.suppress(ConnectionResetError, BrokenPipeError):
            super().handle()

    def do_POST(self):
        # Echo the payload and let the client know when the first byte reaches the origin.
        body = bytearray()
        chunked = self.headers.get("Transfer-Encoding", "").lower() == "chunked"
        while True:
            size = int(self.rfile.readline(), 16) if chunked else int(self.headers["Content-Length"])
            if size == 0:
                self.rfile.readline()
                break
            body.extend(self.rfile.read(1))
            self.server.started.set()
            body.extend(self.rfile.read(size - 1))
            if not chunked:
                break
            self.rfile.read(2)
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.server.failed.is_set():
            self.close_connection = True
            return
        if self.path == "/api/slow":
            self.server.started.set()
            self.server.release.wait(5)
        if self.path == "/api/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", "18")
            self.end_headers()
            self.wfile.write(b"data: a\n\n")
            self.server.release.wait(15)
            self.wfile.write(b"data: b\n\n")
            return
        if self.path == "/api/ws" and self.headers.get("Upgrade", "").lower() == "websocket":
            self.send_response(101)
            self.send_header("Connection", "Upgrade")
            self.send_header("Upgrade", "websocket")
            self.send_header("Sec-WebSocket-Accept", "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
            self.end_headers()
            self.close_connection = True
            if self.rfile.read(8) == b"\x81\x82\x01\x02\x03\x04ik":
                self.wfile.write(b"\x81\x02hi")
            return
        payload = f"{self.server.server_port} {self.client_address[1]} {self.path}".encode()
        if self.path == "/api/headers":
            payload = f"{self.headers['Host']} {self.headers.get('X-Forwarded-For', '')}".encode()
        try:
            self.send_response(200)
            if self.path == "/api/cached":
                self.send_header("Cache-Control", "public, max-age=60")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass  # The timeout test has already closed the upstream connection.


@contextlib.contextmanager
def origin(tls=False, handler=Origin):
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        if tls:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(CERTS / "localhost.pem", CERTS / "localhost-key.pem")
            server.socket = context.wrap_socket(server.socket, server_side=True)
        server.failed = threading.Event()
        server.started = threading.Event()
        server.release = threading.Event()
        worker = threading.Thread(target=server.serve_forever, args=(0.05,))
        worker.start()
        try:
            yield server
        finally:
            server.release.set()
            server.shutdown()
            worker.join()


class Paced(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.path = Path(work.name) / "config.toml"
        # Hold both bindings while choosing ports so the OS cannot reuse one for the other.
        with socket.socket() as sock, socket.socket() as admin:
            sock.bind(("127.0.0.1", 0))
            admin.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
            self.admin_port = admin.getsockname()[1]
        self.listen = f'listen = "127.0.0.1:{self.port}"\n'
        self.site = '[[site]]\nhosts = ["localhost"]\n'
        self.log_config = '[observability]\naccess_log = "access.jsonl"\n'
        self.log_path = self.path.parent / "access.jsonl"
        self.proxy = '[[site.proxy]]\nprefix = "/api"\nupstreams = ["http://127.0.0.1:9001"]\n'

    def check(self, content, error=None):
        self.path.write_text(content)
        result = subprocess.run([BINARY, "check", "-c", self.path], capture_output=True, text=True, timeout=10)
        if error is None:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(error, result.stderr)

    @contextlib.contextmanager
    def run_server(self, content):
        self.check(content)
        with subprocess.Popen([BINARY, "run", "-c", self.path], stderr=subprocess.PIPE, text=True) as process:
            try:
                for _ in range(200):
                    if process.poll() is not None:
                        self.fail(process.stderr.read())
                    try:
                        with socket.create_connection(("127.0.0.1", self.port), timeout=.2):
                            break
                    except OSError:
                        time.sleep(.025)
                else:
                    self.fail("paced failed to listen")
                yield process
                if process.poll() is None:
                    process.terminate()
                self.assertEqual(process.wait(timeout=5), 0, process.stderr.read())
            finally:
                if process.poll() is None:
                    process.kill()

    def client(self):
        client = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(client.close)
        return client

    def get(self, client, path, host="localhost", expected=200):
        client.request("GET", path, headers={"Host": host})
        reply = client.getresponse()
        body = reply.read().decode()
        self.assertEqual(reply.status, expected, body)
        return body

    def test_config(self):
        good = self.listen + self.site + self.proxy
        for content, message in [
            ("[oops", "config.toml"),
            (good + "unknown = true", "unknown"),
            ("workers = 0\n" + good, "workers"),
            ("workers = 1.5\n" + good, "workers"),
            (good.replace("127.0.0.1:", "example.org:", 1), "listen"),
            (good.replace("9001", "65536"), "site.proxy"),
            (good + self.site.replace("localhost", "LOCALHOST.") + self.proxy, "hosts"),
            (good + self.proxy, "site.proxy"),
            (good + 'strip_prefix = "false"', "strip_prefix"),
            (good + 'balance = "random"', "balance"),
            (good + 'timeout_ms = -1', "timeout_ms"),
            ("http3 = true\n" + good, "requires a top-level tls"),
            ("max_connections = 0\n" + good, "max_connections"),
            ("max_requests_per_connection = 0\n" + good, "max_requests_per_connection"),
            ("max_requests_per_connection = 10000001\n" + good, "max_requests_per_connection"),
            ("max_request_bytes = -1\n" + good, "max_request_bytes"),
            ("drain_timeout_ms = 86400001\n" + good, "drain_timeout_ms"),
            (good + "max_connections = 2\nmax_idle_connections = 3", "max_idle_connections"),
            (good + "cache_bytes = -1", "cache_bytes"),
            (good + "max_tunnels = -1", "max_tunnels"),
            (good + "tunnel_timeout_ms = 0", "tunnel_timeout_ms"),
            (good + "stream_timeout_ms = 1.5", "stream_timeout_ms"),
            (good + 'forwarded = "all"', "forwarded"),
            (good + 'upstream_authority = "a/b"', "site.proxy"),
            (good + "relay_threshold = -1", "relay_threshold"),
            (good + 'preserve_host = true\nupstream_authority = "backend"', "site.proxy"),
            (good + 'trusted_proxies = ["127.0.0.1"]', "trusted_proxies"),
            (good + 'forwarded = "both"\ntrusted_proxies = ["bogus"]', "site.proxy"),
            (good + 'upstream_ca = "missing.pem"', "upstream_ca"),
            (good.replace('["http://127.0.0.1:9001"]', "[]"), "upstreams"),
            (self.listen + self.site, "site"),
            (self.listen + self.site + '[[site.files]]\nprefix = "/"\ndirectory = "missing"', "site.files"),
        ]:
            with self.subTest(content=content):
                self.check(content, message)
        self.check(good + 'balance = "least_connections"')
        self.check(good.replace("127.0.0.1:", "[::1]:", 1))

    def admin(self):
        port = self.admin_port
        client = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
        self.addCleanup(client.close)
        return f'[observability]\nlisten = "127.0.0.1:{port}"\n', client

    def after_tcp_drain(self, admin):
        # A TLS alert or a protocol error response can reach the client before
        # the worker has recorded the failure and released its connection slot.
        deadline = time.monotonic() + 3
        while "paced_tcp_connections_active 0\n" not in (snapshot := self.get(admin, "/metrics")):
            self.assertLess(time.monotonic(), deadline, snapshot)
            time.sleep(.01)
        return snapshot

    def test_request_limit_per_connection(self):
        # Each connection carries exactly two requests. Curl reports how
        # many new connections each successive transfer needed.
        root = self.path.parent / "public"
        root.mkdir()
        (root / "index.html").write_text("OK")
        listen = self.listen + "max_requests_per_connection = 2\n"
        files = self.site + '[[site.files]]\nprefix = "/"\ndirectory = "public"\n'
        with self.run_server(listen + files):
            client = self.client()
            for _ in range(2):
                self.assertEqual(self.get(client, "/"), "OK")
                self.assertIsNotNone(client.sock)
                self.assertEqual(self.get(client, "/"), "OK")
                self.assertIsNone(client.sock)
        if not (TLS and CURL):
            return
        for filename in ("localhost.pem", "localhost-key.pem"):
            shutil.copy(CERTS / filename, self.path.parent)
        tls = '[tls]\ncertificate = "localhost.pem"\nkey = "localhost-key.pem"\n'
        with self.run_server(listen + ("http3 = true\n" if HTTP3 else "") + tls + files):
            for version, option in (("2", "--http2"), ("3", "--http3-only")):
                if not (HTTP2 if version == "2" else HTTP3):
                    continue
                with self.subTest(protocol=version):
                    reuse = (1, 0) * 6
                    command = [CURL, option, "--noproxy", "*", "--cacert", CERTS / "ca.pem",
                               "--resolve", f"localhost:{self.port}:127.0.0.1", "-fsS", "--fail-early",
                               "-w", " %{http_version} %{num_connects}\\n",
                               *([f"https://localhost:{self.port}/"] * len(reuse))]
                    result = subprocess.run(command, capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.splitlines(), [f"OK {version} {n}" for n in reuse])

    def test_ready_to_run_static_site(self):
        files = BUNDLE or Path(__file__).resolve().parents[2] / "apps" / "paced"
        if BUNDLE:
            self.assertEqual(BINARY, (files / "paced").resolve())
            manifest = json.loads((files / "manifest.json").read_text())
            self.assertEqual(manifest["build"], json.loads(subprocess.check_output([BINARY, "--features"], timeout=5)))
            expected = manifest["sha256"]
            self.assertEqual(set(expected), {p.relative_to(files).as_posix() for p in files.rglob("*")
                                             if p.is_file() and p.name != "manifest.json"})
            for name, digest in expected.items():
                self.assertEqual(hashlib.sha256((files / name).read_bytes()).hexdigest(), digest, name)
        shutil.copytree(files / "public", self.path.parent / "public")
        page = (files / "public" / "index.html").read_text(encoding="utf-8")
        config = (files / "static.toml").read_text().replace("127.0.0.1:8080", f"127.0.0.1:{self.port}")
        with self.run_server(config):
            client = self.client()
            self.assertEqual(self.get(client, "/"), page)
            self.assertEqual(self.get(client, "/", host="127.0.0.1"), page)
            self.get(client, "/pace.toml", expected=404)
            self.get(client, "/manifest.json", expected=404)
            self.get(client, "/", host="other.invalid", expected=404)
            client.close()

    def test_tutorial(self):
        # Exercise exactly the published example except for ephemeral ports.
        docs = Path(__file__).resolve().parents[2] / "docs" / "tutorial"

        def lesson(suffix):
            text = (docs / f"19-paced{suffix}.md").read_text(encoding="utf-8")
            return text.split("```toml\n", 1)[1].split("```", 1)[0]

        config = lesson("")
        self.assertEqual(config, lesson(".zh"))
        public = self.path.parent / "public"
        public.mkdir()
        (public / "index.html").write_text("hello from paced\n")
        _, admin = self.admin()
        with origin() as upstream:
            for old, new in [(8080, self.port), (9090, self.admin_port), (9001, upstream.server_port)]:
                config = config.replace(f"127.0.0.1:{old}", f"127.0.0.1:{new}")
            with self.run_server(config):
                client = self.client()
                self.assertEqual(self.get(client, "/"), "hello from paced\n")
                self.assertTrue(self.get(client, "/api/index.html?q=1").endswith(" /index.html?q=1"))
                self.get(client, "/", host="other.invalid", expected=404)
                self.assertEqual(self.get(admin, "/healthz").strip(), "ok")
                self.assertIn("paced_requests_total", self.get(admin, "/metrics"))
                upstream.failed.set()
                self.assertEqual(self.get(client, "/"), "hello from paced\n")
                self.get(client, "/api/index.html?q=1", expected=502)
                self.assertEqual(self.get(admin, "/healthz").strip(), "ok")
                client.close()
                admin.close()
        rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertEqual([row["status"] for row in rows], [200, 200, 404, 200, 502])
        self.assertEqual(rows[1]["path"], "/api/index.html")

    def test_build_features(self):
        features = json.loads(subprocess.check_output([BINARY, "--features"], text=True, timeout=5))
        version = subprocess.check_output([BINARY, "--version"], text=True, timeout=5).strip()
        self.assertEqual(version, f"paced {features['version']} crypto={features['crypto']}")
        enabled = features["features"]
        if EXPECT_FEATURES:
            self.assertCountEqual(enabled, EXPECT_FEATURES.split(","))
        self.assertIn("http1", enabled)
        self.assertEqual(len(enabled), len(set(enabled)))
        self.assertEqual("tls" in enabled, TLS)
        self.assertEqual("http2" in enabled, HTTP2)
        self.assertEqual("http3" in enabled, HTTP3)

    def test_provider_and_protocol_errors(self):
        version = subprocess.check_output([BINARY, "--version"], text=True, timeout=5).strip()
        backend = version.split("crypto=")[-1]
        self.assertIn(backend, ("openssl", "openssl4", "aws-lc") if TLS else ("none",))
        if PROVIDER:
            self.assertEqual(backend, PROVIDER)
        options, admin = self.admin()
        with self.run_server(self.listen + options + self.site + self.proxy):
            def send(data):
                with socket.create_connection(("127.0.0.1", self.port), timeout=3) as sock:
                    sock.sendall(data)
                    return sock.recv(4096)

            client = self.client()
            self.get(client, "/missing", expected=404)
            client.close()
            self.assertIn(b"400", send(b"GET / HTTP/1.1\r\nBad Header\r\n\r\n"))
            if HTTP2:
                # HTTP/2 connection preface followed by a SETTINGS frame of invalid length.
                send(b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n" + bytes.fromhex("00000104000000000000"))
            response = self.after_tcp_drain(admin)
            self.assertIn(f'paced_build_info{{crypto="{backend}"}} 1\n', response)
            self.assertIn('paced_protocol_errors_total{protocol="http1"} 1\n', response)
            if HTTP2:
                self.assertIn('paced_protocol_errors_total{protocol="http2"} 1\n', response)
            self.assertIn("paced_quic_connections_active 0\n", response)
            self.assertIn("paced_quic_connections_total 0\n", response)

    def test_quic_metrics(self):
        if not AIOQUIC:
            self.skipTest("requires --http3 --aioquic")
        import asyncio
        from aioquic.asyncio import connect
        from aioquic.quic.configuration import QuicConfiguration

        options, metrics = self.admin()
        for name in ("localhost.pem", "localhost-key.pem"):
            shutil.copy(CERTS / name, self.path.parent)
        config = ("http3 = true\n" + self.listen + options +
                  '[tls]\ncertificate = "localhost.pem"\nkey = "localhost-key.pem"\n' + self.site + self.proxy)

        async def wait_for(sample):
            deadline = time.monotonic() + 3
            while sample not in (snapshot := self.get(metrics, "/metrics")):
                self.assertLess(time.monotonic(), deadline, snapshot)
                await asyncio.sleep(.02)

        async def check():
            quic = QuicConfiguration(is_client=True, alpn_protocols=["h3"], server_name="localhost")
            quic.load_verify_locations(cafile=str(CERTS / "ca.pem"))
            async with connect("127.0.0.1", self.port, configuration=quic) as peer:
                await wait_for("paced_quic_connections_active 1\n")
                # A control stream must begin with SETTINGS. DATA is invalid here.
                _, stream = await peer.create_stream(is_unidirectional=True)
                stream.write(b"\x00\x00\x00")
                await wait_for('paced_protocol_errors_total{protocol="http3"} 1\n')
            await wait_for("paced_quic_connections_active 0\n")
            self.assertIn("paced_quic_connections_total 1\n", self.get(metrics, "/metrics"))

        with self.run_server(config):
            asyncio.run(asyncio.wait_for(check(), 10))

    def test_pool_gauges(self):
        with origin() as a:
            options, admin = self.admin()
            config = self.listen + options + self.site + self.proxy.replace("9001", str(a.server_port))
            peer = '{site="localhost",prefix="/api",upstream="1"}'
            def check(opened, idle, created):
                response = self.get(admin, "/metrics")
                for key, value in (("open", opened), ("idle", idle), ("created_total", created)):
                    self.assertIn(f"paced_upstream_connections_{key}{peer} {value}\n", response)
            with self.run_server(config):
                check(0, 0, 0)
                client = self.client()
                self.get(client, "/api/items")
                check(1, 1, 1)
                client.request("GET", "/api/slow", headers={"Host": "localhost"})
                self.assertTrue(a.started.wait(3))
                try:
                    check(1, 0, 1)
                finally:
                    a.release.set()
                client.getresponse().read()
                check(1, 1, 1)
                a.failed.set()
                self.get(client, "/api", expected=502)
                check(0, 0, 2)

    def test_observability(self):
        port = self.admin_port
        options = f'[observability]\nlisten = "127.0.0.1:{port}"\naccess_log = "access.jsonl"\n'
        log = self.path.parent / "access.jsonl"
        with origin() as a:
            config = self.listen + 'workers = 2\n' + options + self.site + self.proxy.replace("9001", str(a.server_port))
            self.check(config)
            self.assertFalse(log.exists())
            for setting in ('listen = "0.0.0.0:8000"', 'listen = "[::]:8000"',
                            f'listen = "127.0.0.1:{self.port}"', 'access_log = "config.toml"',
                            'access_log = "missing/log"', 'queue_capacity = 2', 'access_log = "x"\nqueue_capacity = 0'):
                self.check(config.replace(options, "[observability]\n" + setting + "\n"),
                           "queue_capacity" if " = 0" in setting else "observability")
            with self.run_server(config):
                metrics = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
                self.addCleanup(metrics.close)
                client = self.client()
                self.get(client, "/metrics", expected=404)
                self.assertEqual(self.get(metrics, "/healthz"), "ok\n")
                self.get(metrics, "/api", expected=404)
                client.request("GET", "/api/slow", headers={"Host": "localhost", "Authorization": "secret"})
                self.assertTrue(a.started.wait(3))
                peer = 'site="localhost",prefix="/api",upstream="1"'
                pending = self.get(metrics, "/metrics")
                self.assertIn('paced_upstream_requests_active{' + peer + '} 1\n', pending)
                self.assertRegex(pending, r"paced_tcp_connections_active [1-9]")
                self.assertIn("paced_tcp_connections_rejected_total 0\n", pending)
                a.release.set()
                reply = client.getresponse()
                self.assertEqual(reply.status, 200)
                reply.read()
                client.close()
                self.get(client, "/api/items?key=secret")
                self.get(client, "/api/items", host="unmatched.test", expected=404)
                response = self.get(metrics, "/metrics")
                self.assertIn('paced_upstream_requests_total{' + peer + ',status="2xx"} 2\n', response)
                self.assertIn('paced_requests_total{site="_default",status="4xx"} 1\n', response)
                self.assertIn('paced_upstream_requests_active{' + peer + '} 0\n', response)
                self.assertIn('paced_upstream_request_duration_seconds_count{' + peer + '} 2\n', response)
                self.assertIn('paced_request_duration_seconds_bucket{site="localhost",le="+Inf"} 3\n', response)
                self.assertIn('paced_access_log_dropped_total 0\n', response)
                self.assertNotIn("unmatched.test", response)
                metrics.close()
                deadline = time.monotonic() + 3
                while log.read_text().count("\n") < 4:
                    self.assertLess(time.monotonic(), deadline, "log was not flushed while serving")
                    time.sleep(.02)
            raw = log.read_text()
            self.assertNotIn("secret", raw)
            self.assertNotIn("client_ip", raw)
            rows = [json.loads(line) for line in raw.splitlines()]
            self.assertEqual([row["status"] for row in rows], [404, 200, 200, 404])
            self.assertEqual(rows[2]["path"], "/api/items")
            self.assertEqual(rows[2]["upstream"], 1)
            self.assertGreater(rows[1]["duration_us"], 0)
            self.assertFalse(rows[1]["aborted"])

    def test_log_only(self):
        with origin() as a:
            config = self.listen + self.log_config + "log_client_ip = true\n"
            config += self.site + self.proxy.replace("9001", str(a.server_port))
            for extra in ("", "cache_bytes = 1048576"):
                with self.run_server(config + extra):
                    client = self.client()
                    self.get(client, "/api/cached")
                    self.get(client, "/api/cached")
            rows = [json.loads(line) for line in (self.path.parent / "access.jsonl").read_text().splitlines()]
            self.assertEqual(len(rows), 4)
            self.assertEqual(rows[0]["client_ip"], "127.0.0.1")
            self.assertEqual([r["reused"] for r in rows], [False, True, False, False])
            self.assertEqual([r["cache_hit"] for r in rows], [False, False, False, True])

    def test_admin_port_in_use(self):
        with socket.socket() as admin:
            admin.bind(("127.0.0.1", self.admin_port))
            admin.listen()
            admin_port = admin.getsockname()[1]
            config = self.listen + f'[observability]\nlisten = "127.0.0.1:{admin_port}"\n' + self.site + self.proxy
            self.check(config)
            result = subprocess.run([BINARY, "run", "-c", self.path], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertNotIn("listening on", result.stdout)

    def test_concurrent_log_batches(self):
        config = self.listen + "workers = 4\n" + self.log_config + "queue_capacity = 1024\n"
        clients = [self.client() for _ in range(8)]
        # Exercise owned paths, JSON escapes and ordering across batches.
        paths = [[f'/missing/{i}/"quoted"\\path/{j}' for j in range(81)] for i in range(len(clients))]

        def send(client, requests):
            for path in requests:
                self.get(client, path + "?key=secret", expected=404)

        with self.run_server(config + self.site + self.proxy):
            with concurrent.futures.ThreadPoolExecutor(len(clients)) as pool:
                list(pool.map(send, clients, paths))
            self.get(clients[0], "/last", expected=404)
        rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertCountEqual([r["path"] for r in rows], [p for group in paths for p in group] + ["/last"])
        for i, group in enumerate(paths):
            self.assertEqual([r["path"] for r in rows if r["path"].startswith(f"/missing/{i}/")], group)

    def test_log_queue_accounting(self):
        port = self.admin_port
        config = self.listen + self.log_config + f'queue_capacity = 1\nlisten = "127.0.0.1:{port}"\n'
        with self.run_server(config + self.site + self.proxy):
            client = self.client()
            for _ in range(200):
                self.get(client, "/unmatched", expected=404)
            metrics = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
            self.addCleanup(metrics.close)
            response = self.get(metrics, "/metrics")
            line = next(s for s in response.splitlines() if s.startswith("paced_access_log_dropped_total "))
            dropped = int(line.split()[1])
            self.assertIn('paced_requests_total{site="localhost",status="4xx"} 200\n', response)
        written = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertTrue(written)
        self.assertEqual(len(written) + dropped, 200)

    @unittest.skipUnless(os.name == "posix", "requires POSIX file size limits")
    def test_log_write_failure(self):
        import resource
        port = self.admin_port
        config = self.listen + self.log_config + f'listen = "127.0.0.1:{port}"\n'
        self.check(config + self.site + self.proxy)

        def deny_file_writes():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))

        with subprocess.Popen([BINARY, "run", "-c", self.path], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, preexec_fn=deny_file_writes) as process:
            try:
                self.assertTrue(select.select([process.stdout], [], [], 5)[0])
                self.assertIn(b"listening", process.stdout.readline())
                client = self.client()
                self.get(client, "/missing", expected=404)
                metrics = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
                self.addCleanup(metrics.close)
                deadline = time.monotonic() + 3
                while "paced_access_log_write_failures_total 1\n" not in self.get(metrics, "/metrics"):
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.02)
                self.get(client, "/still-serving", expected=404)
                process.terminate()
                self.assertEqual(process.wait(timeout=5), 0)
            finally:
                if process.poll() is None:
                    process.kill()

    def test_fixed_upstream_authority(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
            with self.run_server(config + 'upstream_authority = "backend:8080"\nforwarded = "both"\n'):
                self.assertEqual(self.get(self.client(), "/api/headers"), "backend:8080 127.0.0.1")

    def test_headers_and_cache(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
            config += 'preserve_host = true\nforwarded = "both"\ncache_bytes = 1048576\n'
            for trusted in (False, True):
                extra = 'trusted_proxies = ["127.0.0.0/8"]' if trusted else ""
                with self.run_server(config + extra):
                    client = self.client()
                    client.request("GET", "/api/headers", headers={"Host": "localhost", "X-Forwarded-For": "192.0.2.1"})
                    self.assertEqual(client.getresponse().read(), b"localhost " +
                                     (b"192.0.2.1, " if trusted else b"") + b"127.0.0.1")
                    first = self.get(client, "/api/cached")
                    a.failed.set()
                    try:
                        self.assertEqual(self.get(client, "/api/cached"), first)
                    finally:
                        a.failed.clear()

    def test_streaming(self):
        with origin() as a:
            config = self.listen + self.log_config + self.site + self.proxy.replace("9001", str(a.server_port))
            with self.run_server(config):
                client = self.client()
                client.request("GET", "/api/events", headers={"Host": "localhost", "Accept": "text/event-stream"})
                reply = client.getresponse()
                self.assertEqual(reply.status, 200)
                self.assertEqual(reply.read(9), b"data: a\n\n")
                a.release.set()
                self.assertEqual(reply.read(), b"data: b\n\n")
                client.putrequest("POST", "/api/upload", skip_host=True)
                client.putheader("Host", "localhost")
                client.putheader("Content-Length", "65537")
                client.endheaders(b"x" * 65536)
                self.assertTrue(a.started.wait(3), "origin did not receive the partial upload")
                client.send(b"y")
                self.assertEqual(client.getresponse().read(), b"x" * 65536 + b"y")
        rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertEqual([r["status"] for r in rows], [200, 200])

    def test_limits(self):
        with origin() as a:
            config = "max_request_bytes = 8\n" + self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
            with self.run_server(config):
                # An upload limit must not truncate a larger response on the same listener.
                self.assertGreater(len(self.get(self.client(), "/api/items")), 8)
            with self.run_server(config + "max_response_bytes = 8"):
                self.get(self.client(), "/api/items", expected=502)
                client = self.client()
                client.request("POST", "/api/upload", b"123456789", {"Host": "localhost"})
                self.assertEqual(client.getresponse().status, 413)
                self.assertFalse(a.started.is_set())
                client = self.client()
                client.request("POST", "/api/upload", b"12345678", {"Host": "localhost"})
                self.assertEqual(client.getresponse().read(), b"12345678")

    def test_forwarded_fixed_body(self):
        data = bytes(range(256)) * 768 + b"odd tail"

        class Segmented(Origin):
            def do_GET(self):
                target = self.path.rsplit("/", 1)[1]
                length = len(data) if target == "eof" else int(target)
                self.send_response(200)
                self.send_header("Content-Length", str(length))
                self.send_header("X-Connection", str(self.client_address[1]))
                self.end_headers()
                if length > len(data):
                    # A limit violation must be rejected from the header alone.
                    return
                if target == "eof":
                    self.wfile.write(data[:65537])
                    self.close_connection = True
                    return
                if length == 8192:
                    time.sleep(.015)
                for offset in range(0, length, 11329):
                    self.wfile.write(data[offset:min(length, offset + 11329)])

        for tls in ([False, True] if TLS else [False]):
            with self.subTest(tls=tls), origin(tls=tls, handler=Segmented) as server:
                config = self.listen + self.site + self.proxy.replace("9001", str(server.server_port))
                config += f"max_response_bytes = {len(data)}\n"
                if tls:
                    shutil.copy(CERTS / "ca.pem", self.path.parent)
                    config = config.replace("http:", "https:") + 'upstream_ca = "ca.pem"\n'
                with self.run_server(config):
                    client = self.client()
                    ports = set()
                    for size in (8192, 65536, len(data), 0, 8191, 65537, 16385, 64):
                        client.request("GET", f"/api/{size}", headers={"Host": "localhost"})
                        reply = client.getresponse()
                        self.assertEqual(reply.status, 200)
                        self.assertEqual(reply.getheader("Content-Length"), str(size))
                        self.assertEqual(reply.read(), data[:size])
                        ports.add(int(reply.getheader("X-Connection")))
                    self.assertEqual(len(ports), 1)
                    self.get(client, "/api/eof", expected=502)
                with self.run_server(config):
                    self.get(self.client(), f"/api/{len(data) + 1}", expected=502)
                if HTTP2 and CURL and TLS and not tls:
                    for filename in ("localhost.pem", "localhost-key.pem"):
                        shutil.copy(CERTS / filename, self.path.parent)
                    settings = '[tls]\ncertificate = "localhost.pem"\nkey = "localhost-key.pem"\n'
                    with self.run_server(self.listen + settings + config[len(self.listen):]):
                        sizes = (65499, 65500, 65501, len(data), 1)
                        command = [CURL, "--http2", "--noproxy", "*", "--cacert", CERTS / "ca.pem",
                                   "--resolve", f"localhost:{self.port}:127.0.0.1", "-fsS", "--fail-early",
                                   "-w", "%{http_version}", *[f"https://localhost:{self.port}/api/{n}" for n in sizes]]
                        self.assertEqual(subprocess.check_output(command, timeout=15),
                                         b"".join(data[:n] + b"2" for n in sizes))

    def test_small_response_pipeline(self):
        data = bytes(range(256)) * 9

        class Small(Origin):
            def do_GET(self):
                size = int(self.path.split("/")[-1])
                head = (f"HTTP/1.1 200 OK\r\nContent-Length: {size}\r\n"
                        "Connection: X-Private\r\nX-Private: omit\r\n"
                        f"X-Size: {size}\r\n").encode()
                if size == 1:
                    head += b"X-Large: " + b"a" * 2500 + b"\r\n"
                self.wfile.write(head + b"\r\n" + data[:size])

        with origin(handler=Small) as server:
            base = self.listen + self.log_config + self.site + self.proxy.replace("9001", str(server.server_port))
            sizes = (1024, 2048, 2049, 0, 1, 1023, 1024)
            for threshold in (0, 131072, 1024):
                with self.run_server(base + f"relay_threshold = {threshold}\n"), \
                        socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
                    client.sendall(b"".join(
                        f"GET /api/{n} HTTP/1.1\r\nHost: localhost\r\nConnection: {mode}\r\n\r\n".encode()
                        for n, mode in zip(sizes, ["keep-alive"] * (len(sizes) - 1) + ["close"])
                    ))
                    with client.makefile("rb") as stream:
                        wire = stream.read()
                    lengths = []
                    for n in sizes:
                        head, wire = wire.split(b"\r\n\r\n", 1)
                        lengths.append(len(head) + 4 + n)
                        self.assertTrue(head.startswith(b"HTTP/1.1 200 "))
                        fields = head.lower().split(b"\r\n")
                        self.assertEqual(fields.count(f"content-length: {n}".encode()), 1)
                        self.assertIn(f"x-size: {n}".encode(), fields)
                        self.assertNotIn(b"x-private", head.lower())
                        self.assertEqual(head.lower().count(b"\r\ndate: "), 1)
                        self.assertEqual(wire[:n], data[:n])
                        wire = wire[n:]
                    self.assertEqual(wire, b"")
                if os.name == "posix":
                    rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
                    self.assertEqual([r["bytes_sent"] for r in rows], lengths)
                    self.assertEqual([r["body_bytes_sent"] for r in rows], list(sizes))
                    self.assertEqual([r["relayed"] for r in rows], [0 < threshold <= n for n in sizes])
                    self.log_path.unlink()

    @unittest.skipUnless(os.name == "posix", "direct TCP forwarding requires gather writes")
    def test_bounded_response_relay(self):
        threshold = 128 * 1024
        data = bytes(range(256)) * 512 + b"!"

        class Relay(Origin):
            def do_HEAD(self):
                self.send_response(200)
                self.send_header("Content-Length", str(threshold))
                self.end_headers()

            def do_GET(self):
                name = self.path.split("/")[-1]
                size = int(name) if name.isdigit() else threshold
                self.send_response(200)
                self.send_header("X-Port", str(self.client_address[1]))
                self.send_header("X-Private", "omit")
                self.send_header("Connection", "X-Private")
                if name == "chunked":
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    self.wfile.write(b"3\r\nabc\r\n0\r\nX-End: yes\r\n\r\n")
                    return
                self.send_header("Content-Length", str(size))
                self.end_headers()
                if size > len(data):
                    return
                self.wfile.write(data[:1024])
                if name == "short":
                    self.close_connection = True
                    return
                if name in ("paused", "stall"):
                    self.server.release.wait(10)
                self.wfile.write(data[1024:size])

        with origin(handler=Relay) as server:
            base = self.listen + self.site + self.proxy.replace("9001", str(server.server_port))
            base += f"max_response_bytes = {len(data)}\n"
            relay = f"relay_threshold = {threshold}\n"
            with self.run_server(self.listen + self.log_config + base[len(self.listen):] + relay):
                client = self.client()
                def fetch(name, method="GET"):
                    client.request(method, f"/api/{name}", headers={"Host": "localhost"})
                    return client.getresponse()

                reply = fetch("paused")
                self.assertEqual(reply.read(1024), data[:1024])
                server.release.set()
                self.assertEqual(reply.read(), data[1024:threshold])
                port = reply.getheader("X-Port")
                for size in (threshold - 1, threshold, threshold + 1):
                    reply = fetch(size)
                    self.assertEqual(reply.getheader("X-Port"), port)
                    self.assertIsNone(reply.getheader("X-Private"))
                    self.assertIsNone(reply.getheader("Transfer-Encoding"))
                    self.assertEqual(reply.getheader("Content-Length"), str(size))
                    self.assertEqual(reply.read(), data[:size])
                self.assertEqual(fetch("head", "HEAD").read(), b"")
                self.assertEqual(fetch("chunked").read(), b"abc")
                self.get(client, f"/api/{len(data) + 1}", expected=502)
                reply = fetch("short")
                self.assertEqual(reply.status, 200)
                with self.assertRaises(http.client.IncompleteRead) as failure:
                    reply.read()
                self.assertEqual(failure.exception.partial, data[:1024])
                client.close()
            rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
            self.assertEqual((rows[-1]["status"], rows[-1]["aborted"]), (200, True))
            self.assertFalse(rows[0]["aborted"])
            self.assertEqual([r["relayed"] for r in rows], [True, False, True, True, False, False, False, True])
            self.assertEqual([r["body_bytes_sent"] for r in rows[:6]],
                             [threshold, threshold - 1, threshold, threshold + 1, 0, 3])
            self.assertEqual(rows[-1]["body_bytes_sent"], 1024)
            self.assertTrue(all(r["bytes_sent"] > r["body_bytes_sent"] for r in rows))
            for extra in ("", "relay_threshold = 0\n", relay + "cache_bytes = 1048576\n",
                          f"relay_threshold = {threshold + 1}\n"):
                with self.run_server(base + extra):
                    self.get(self.client(), "/api/short", expected=502)
            server.release.clear()
            with self.run_server(base + relay + "stream_idle_timeout_ms = 250\n"):
                client = self.client()
                reply = fetch("stall")
                self.assertEqual(reply.status, 200)
                with self.assertRaises(http.client.IncompleteRead) as failure:
                    reply.read()
                self.assertEqual(failure.exception.partial, data[:1024])
                server.release.set()
            with self.run_server(base + relay), socket.create_connection(("127.0.0.1", self.port), timeout=5) as sock:
                sock.sendall(b"GET /api/131072 HTTP/1.1\r\nHost: localhost\r\n\r\n"
                             b"GET /api/131073 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
                with sock.makefile("rb") as stream:
                    wire = stream.read()
                first = wire.split(b"\r\n\r\n", 1)[1]
                self.assertEqual(first[:threshold], data[:threshold])
                self.assertTrue(first[threshold:].startswith(b"HTTP/1.1 200 "))
                self.assertEqual(first[threshold:].split(b"\r\n\r\n", 1)[1], data)
            server.release.clear()
            with self.run_server(base + relay) as process:
                client = self.client()
                reply = fetch("paused")
                self.assertEqual(reply.read(1024), data[:1024])
                process.terminate()
                server.release.set()
                self.assertEqual(reply.read(), data[1024:threshold])

    @unittest.skipUnless(os.name == "posix", "direct TCP forwarding requires gather writes")
    def test_relay_disconnect_does_not_cool_origin(self):
        class Waiting(Origin):
            def do_GET(self):
                if self.path != "/api/wait":
                    return super().do_GET()
                self.send_response(200)
                self.send_header("Content-Length", "1048576")
                self.end_headers()
                self.wfile.write(b"a")
                self.server.release.wait(5)
                self.wfile.write(b"b" * 1048575)

        with origin(handler=Waiting) as first, origin() as second:
            settings, admin = self.admin()
            settings += 'access_log = "access.jsonl"\n'
            peers = f'["http://127.0.0.1:{first.server_port}", "http://127.0.0.1:{second.server_port}"]'
            proxy = self.proxy.replace('["http://127.0.0.1:9001"]', peers)
            config = self.listen + "workers = 1\n" + settings + self.site + proxy
            with self.run_server(config + "relay_threshold = 131072\nfail_timeout_ms = 30000\n"):
                with socket.create_connection(("127.0.0.1", self.port), timeout=3) as sock:
                    sock.sendall(b"GET /api/wait HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    with sock.makefile("rb") as stream:
                        while stream.readline() not in (b"\r\n", b""):
                            pass
                        self.assertEqual(stream.read(1), b"a")
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                first.release.set()
                self.after_tcp_drain(admin)
                client = self.client()
                for peer in (second, first):
                    self.assertTrue(self.get(client, "/api/ok").startswith(f"{peer.server_port} "))
            rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
            self.assertEqual(len(rows), 3)
            self.assertTrue(rows[0]["aborted"] and rows[0]["relayed"])
            self.assertGreaterEqual(rows[0]["body_bytes_sent"], 1)
            self.assertLess(rows[0]["body_bytes_sent"], 1048576)

    def test_websocket(self):
        with origin() as a:
            config = self.listen + self.log_config + self.site + self.proxy.replace("9001", str(a.server_port))
            for limit, status in [(1, b"101"), (0, b"503")]:
                with self.run_server(config + f"max_tunnels = {limit}"), \
                        socket.create_connection(("127.0.0.1", self.port), timeout=3) as sock, \
                        sock.makefile("rb") as stream:
                    sock.sendall(b"GET /api/ws HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\n"
                                 b"Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                                 b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
                    self.assertEqual(stream.readline().split()[1], status)
                    if limit:
                        while stream.readline() not in (b"\r\n", b""):
                            pass
                        sock.sendall(b"\x81\x82\x01\x02\x03\x04ik")
                        self.assertEqual(stream.read(4), b"\x81\x02hi")
        rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertEqual([r["status"] for r in rows], [101, 503])

    def test_sites_and_pool(self):
        with origin() as a, origin() as b:
            config = self.listen + self.site + f"""
[[site.proxy]]
prefix = "/api"
upstreams = ["http://127.0.0.1:{a.server_port}", "http://127.0.0.1:{b.server_port}"]
[[site]]
hosts = ["*.example"]
[[site.proxy]]
prefix = "/api"
strip_prefix = true
upstreams = ["http://127.0.0.1:{a.server_port}/v1"]
"""
            with self.run_server(config):
                self.check(config)  # check must not bind the occupied port.
                client = self.client()
                replies = [self.get(client, "/api/items?q=1").split() for _ in range(4)]
                self.assertEqual([int(r[0]) for r in replies], [a.server_port, b.server_port] * 2)
                self.assertEqual(replies[:2], replies[2:])  # same upstream client ports
                self.assertEqual({r[2] for r in replies}, {"/api/items?q=1"})
                self.assertTrue(self.get(client, "/api/items?q=1", "x.example").endswith(" /v1/items?q=1"))
                self.get(client, "/api/items", "unknown.test", 404)
                self.get(client, "/apix", expected=404)

    def test_upstream_recovery(self):
        with origin() as healthy, origin() as offline:
            offline.failed.set()
            port = offline.server_port
            config = self.listen + self.site + f"""
[[site.proxy]]
prefix = "/api"
upstreams = ["http://127.0.0.1:{port}", "http://127.0.0.1:{healthy.server_port}"]
"""
            with self.run_server(config):
                client = self.client()
                self.get(client, "/api", expected=502)
                for _ in range(2):
                    self.assertEqual(int(self.get(client, "/api").split()[0]), healthy.server_port)
                offline.failed.clear()
                deadline = time.monotonic() + 4
                while int(self.get(client, "/api").split()[0]) != port:
                    self.assertLess(time.monotonic(), deadline, "origin never left cooldown")
                    time.sleep(.05)

    def test_timeout(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port)) + "timeout_ms = 100"
            with self.run_server(config):
                self.get(self.client(), "/api/slow", expected=504)

    def test_capacity(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port)) + "max_connections = 1"
            with self.run_server(config):
                busy = self.client()
                busy.request("GET", "/api/slow", headers={"Host": "localhost"})
                self.assertTrue(a.started.wait(3))
                try:
                    self.get(self.client(), "/api/items", expected=503)
                finally:
                    a.release.set()
                self.assertTrue(busy.getresponse().read().endswith(b" /api/slow"))
                self.get(self.client(), "/api/items")

    def test_drain(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
            with self.run_server(config) as process:
                client = self.client()
                client.request("GET", "/api/slow", headers={"Host": "localhost"})
                self.assertTrue(a.started.wait(3))
                process.terminate()
                a.release.set()
                self.assertTrue(client.getresponse().read().endswith(b" /api/slow"))
                process.wait(timeout=5)

    def test_file_settings(self):
        files = self.listen + self.site + '[[site.files]]\nprefix = "/"\ndirectory = "public"\n'
        public = self.path.parent / "public"
        public.mkdir()
        index = public / "home.txt"
        index.write_text("hello")
        self.check(files + 'index = "../home.txt"', "site.files")
        self.check(files + 'cache_control = "public\\nprivate"', "site.files")
        with self.run_server(files + 'index = "home.txt"\ncache_bytes = 1048576\ncache_control = "public, max-age=10"'):
            client = self.client()
            client.request("GET", "/", headers={"Host": "localhost"})
            reply = client.getresponse()
            self.assertEqual(reply.getheader("Cache-Control"), "public, max-age=10")
            self.assertEqual(reply.read(), b"hello")
            index.write_text("changed")
            self.assertEqual(self.get(client, "/"), "hello")
        with self.run_server(files + 'index = ""\nmax_file_bytes = 4'):
            self.get(self.client(), "/", expected=404)
            self.get(self.client(), "/home.txt", expected=500)

    def test_files_and_tls(self):
        files = '[[site.files]]\nprefix = "/"\ndirectory = "public"\n'
        public = self.path.parent / "public"
        public.mkdir()
        (public / "index.html").write_text("OK")
        with self.run_server(self.listen + self.site + files):
            self.assertEqual(self.get(self.client(), "/"), "OK")
        tls = '[tls]\ncertificate = "localhost.pem"\nkey = "localhost-key.pem"\n'
        admin_config, metrics = self.admin()
        config = self.listen + admin_config + 'access_log = "access.jsonl"\n' + tls + self.site + files
        if not TLS:
            self.check(config, "--tls=y")
            return
        self.check(config, "config.toml")
        for name in ("localhost.pem", "localhost-key.pem"):
            shutil.copy(CERTS / name, self.path.parent)
        if HTTP3:
            config = "http3 = true\n" + config
        with origin() as a, self.run_server(config + self.proxy.replace("9001", str(a.server_port))):
            # Trust only the repository CA. The test leaf predates the strict AKI requirement.
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.load_verify_locations(cafile=str(CERTS / "ca.pem"))
            context.set_alpn_protocols(["http/1.1"])
            client = http.client.HTTPSConnection("localhost", self.port, context=context, timeout=5)
            self.addCleanup(client.close)
            client.request("GET", "/")
            reply = client.getresponse()
            self.assertEqual(reply.read(), b"OK")
            if HTTP3:
                self.assertIn(f'h3=":{self.port}"', reply.getheader("Alt-Svc", ""))
            client.close()
            with socket.create_connection(("127.0.0.1", self.port), timeout=3) as sock:
                sock.sendall(bytes.fromhex("160303000401000000"))
                sock.shutdown(socket.SHUT_WR)
                with contextlib.suppress(ConnectionResetError):
                    sock.recv(1024)
            self.assertIn("paced_tls_handshake_failures_total 1\n", self.after_tcp_drain(metrics))
            if CURL:
                for version in (["2", "3"] if HTTP3 else ["2"]):
                    command = [CURL, "--http3-only" if version == "3" else "--http2", "--noproxy", "*",
                               "--resolve", f"localhost:{self.port}:127.0.0.1", "--cacert", CERTS / "ca.pem",
                               "-fsS", "-w", " %{http_version}", f"https://localhost:{self.port}/"]
                    result = subprocess.run(command, capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, "OK " + version)
                    command[-1] += "api/items?q=1"
                    result = subprocess.run(command, capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertTrue(result.stdout.endswith(" /api/items?q=1 " + version), result.stdout)
                if HTTP3:
                    self.assertIn("paced_quic_connections_total 2\n", self.get(metrics, "/metrics"))

        rows = [json.loads(line) for line in self.log_path.read_text().splitlines()]
        self.assertEqual(rows[0]["status"], 200)
        if CURL:
            versions = ["HTTP/2", "HTTP/3"] if HTTP3 else ["HTTP/2"]
            self.assertEqual([r["protocol"] for r in rows if r["upstream"]], versions)
            self.assertTrue(all(r["path"] in ("/", "/api/items") for r in rows))

    def test_tls_origin(self):
        if not TLS:
            self.skipTest("requires TLS")
        with origin(tls=True) as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port)).replace("http:", "https:")
            for ca, status in [("sni-ca.pem", 502), ("ca.pem", 200)]:
                shutil.copy(CERTS / ca, self.path.parent)
                with self.run_server(config + f'upstream_ca = "{ca}"'):
                    self.get(self.client(), "/api/items", expected=status)

    def test_sni_and_reload(self):
        if not TLS or not hasattr(signal, "SIGHUP"):
            self.skipTest("requires TLS and SIGHUP")
        for name in ("localhost", "a.example"):
            for suffix in (".pem", "-key.pem"):
                shutil.copy(CERTS / (name + suffix), self.path.parent)
        public = self.path.parent / "public"
        public.mkdir()
        (public / "index.html").write_text("SNI")
        config = self.listen + """
[tls]
certificate = "localhost.pem"
key = "localhost-key.pem"
[[site]]
hosts = ["a.example"]
[site.tls]
certificate = "a.example.pem"
key = "a.example-key.pem"
[[site.files]]
prefix = "/"
directory = "public"
"""
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.load_verify_locations(cafile=str(CERTS / "sni-ca.pem"))
        context.set_alpn_protocols(["http/1.1"])

        def request(host, status):
            with socket.create_connection(("127.0.0.1", self.port), timeout=3) as sock, \
                    context.wrap_socket(sock, server_hostname="a.example") as stream:
                stream.sendall(f"GET / HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode())
                with http.client.HTTPResponse(stream) as response:
                    response.begin()
                    self.assertEqual(response.status, status)
                    if status == 200:
                        self.assertEqual(response.read(), b"SNI")

        with self.run_server(config) as process:
            request("a.example", 200)
            request("b.example", 421)
            for name, expected in [("b.example.pem", "keeping previous certificates"),
                                   ("a.example.pem", "certificates reloaded")]:
                shutil.copy(CERTS / name, self.path.parent / "a.example.pem")
                process.send_signal(signal.SIGHUP)
                self.assertTrue(select.select([process.stderr], [], [], 5)[0], "no reload result")
                self.assertIn(expected, process.stderr.readline())
                request("a.example", 200)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--bundle", type=Path, help="Check an extracted distribution and its manifest")
    parser.add_argument("--tls", action="store_true")
    parser.add_argument("--aioquic", action="store_true")
    parser.add_argument("--http2", action="store_true")
    parser.add_argument("--http3", action="store_true")
    parser.add_argument("--crypto", choices=("openssl", "openssl4", "aws-lc", "none"))
    parser.add_argument("--expect-features", help="Exact comma-separated list of build features")
    parser.add_argument("--curl", help="curl executable with HTTP/2 and optionally HTTP/3")
    args, remaining = parser.parse_known_args()
    BINARY = args.binary.resolve()
    BUNDLE = args.bundle.resolve() if args.bundle else None
    PROVIDER = args.crypto
    EXPECT_FEATURES = args.expect_features
    AIOQUIC = args.aioquic
    if AIOQUIC and not args.http3:
        parser.error("--aioquic requires --http3")
    HTTP2 = args.http2
    HTTP3 = args.http3
    TLS = args.tls or HTTP3
    CURL = args.curl
    unittest.main(argv=[sys.argv[0], *remaining])
