"""Process tests. Run python3 tests/gateway/paced.py PATH_TO_PACED [--tls]."""
import contextlib
import http.client
import http.server
from pathlib import Path
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest


class Origin(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.server.failed.is_set():
            self.close_connection = True
            return
        if self.path == "/api/slow":
            self.server.started.set()
            self.server.release.wait(5)
        payload = f"{self.server.server_port} {self.client_address[1]} {self.path}".encode()
        try:
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass  # The timeout test has already closed the upstream connection.


@contextlib.contextmanager
def origin():
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin) as server:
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
            (good.replace('["http://127.0.0.1:9001"]', "[]"), "upstreams"),
            (self.listen + self.site, "site"),
            (self.listen + self.site + '[[site.files]]\nprefix = "/"\ndirectory = "missing"', "site.files"),
        ]:
            with self.subTest(content=content):
                self.check(content, message)
        self.check(good + 'balance = "least_connections"')
        self.check(good.replace("127.0.0.1:", "[::1]:", 1))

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
        certs = Path(__file__).resolve().parents[1] / "certs"
        for name in ("localhost.pem", "localhost-key.pem"):
            shutil.copy(certs / name, self.path.parent)
        with self.run_server(config):
            # Trust only the repository CA. The test leaf predates the strict AKI requirement.
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.load_verify_locations(cafile=str(certs / "ca.pem"))
            context.set_alpn_protocols(["http/1.1"])
            client = http.client.HTTPSConnection("localhost", self.port, context=context, timeout=5)
            self.addCleanup(client.close)
            self.assertEqual(self.get(client, "/"), "OK")


if __name__ == "__main__":
    BINARY = Path(sys.argv.pop(1)).resolve()
    TLS = "--tls" in sys.argv
    if TLS:
        sys.argv.remove("--tls")
    unittest.main()
