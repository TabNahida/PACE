"""Process tests. Run python3 tests/gateway/paced.py PATH_TO_PACED [--tls] [--http3] [--curl PATH]."""
import argparse
import contextlib
import http.client
import http.server
from pathlib import Path
import select
import shutil
import signal
import socket
import ssl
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
def origin(tls=False):
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin) as server:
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
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        self.listen = f'listen = "127.0.0.1:{self.port}"\n'
        self.site = '[[site]]\nhosts = ["localhost"]\n'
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
            ("max_request_bytes = -1\n" + good, "max_request_bytes"),
            ("drain_timeout_ms = 86400001\n" + good, "drain_timeout_ms"),
            (good + "max_connections = 2\nmax_idle_connections = 3", "max_idle_connections"),
            (good + "cache_bytes = -1", "cache_bytes"),
            (good + "max_tunnels = -1", "max_tunnels"),
            (good + "tunnel_timeout_ms = 0", "tunnel_timeout_ms"),
            (good + "stream_timeout_ms = 1.5", "stream_timeout_ms"),
            (good + 'forwarded = "all"', "forwarded"),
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
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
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

    def test_websocket(self):
        with origin() as a:
            config = self.listen + self.site + self.proxy.replace("9001", str(a.server_port))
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
        config = self.listen + tls + self.site + files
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
    parser.add_argument("--tls", action="store_true")
    parser.add_argument("--http3", action="store_true")
    parser.add_argument("--curl", help="curl executable with HTTP/2 and optionally HTTP/3")
    args, remaining = parser.parse_known_args()
    BINARY = args.binary.resolve()
    HTTP3 = args.http3
    TLS = args.tls or HTTP3
    CURL = args.curl
    unittest.main(argv=[sys.argv[0], *remaining])
