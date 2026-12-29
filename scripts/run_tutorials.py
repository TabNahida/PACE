#!/usr/bin/env python3
"""Run the tutorial programs of examples/tutorials/ from a build tree and check what the chapters promise.

The pages under docs/tutorial/ show these files verbatim (scripts/check_snippets.py checks that). Configure with
--examples=y and build first; a program whose module the build lacks is reported as not built and skipped.

Each check starts the chapter's server, waits until it listens, runs the chapter's client or sends the requests the
chapter shows, and checks the replies. The programs use the fixed loopback ports of the chapters (1080, 8080, 8081,
9000, 9090 to 9095), so the check fails if one of them stays in use for 15 seconds. Servers that run until stopped are
terminated afterwards; the one-connection servers must exit by themselves with status 0. The whole run takes a few
seconds; every wait is bounded.

    python3 scripts/run_tutorials.py --build-dir build/ci

Exit status 1 if a check fails.
"""

import argparse
import contextlib
import errno
import http.server
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOOPBACK = "127.0.0.1"
WAIT = 15.0
RUN = 30.0

# Programs that are built but not run, and why.
NOT_RUN = {
    "chapter13_h3_get": "needs an HTTP/3 server whose certificate the platform trust store accepts",
}


class Failure(Exception):
    pass


class Skip(Exception):
    pass


class Runner:
    def __init__(self, build_dir):
        self.build_dir = build_dir
        self.binaries = {}
        suffix = ".exe" if os.name == "nt" else ""
        for path in sorted(build_dir.rglob(f"chapter*{suffix}"), key=lambda path: path.stat().st_mtime):
            if path.is_file() and os.access(path, os.X_OK):
                self.binaries[path.name.removesuffix(suffix)] = path

    def binary(self, name):
        if name not in self.binaries:
            raise Skip(f"{name} is not built")
        return self.binaries[name]

    @contextlib.contextmanager
    def server(self, name, ports, cwd=ROOT, udp=False):
        # A server that has exited can hold its port a little longer: on io_uring the kernel releases the listening
        # socket only when it tears the ring down, after the process is gone.
        deadline = time.monotonic() + WAIT
        for port in ports:
            while udp_bound(port) if udp else tcp_open(port):
                if time.monotonic() > deadline:
                    raise Failure(f"port {port} is already in use; {name} needs it")
                time.sleep(0.05)
        log = tempfile.TemporaryFile()
        process = subprocess.Popen([str(self.binary(name))], cwd=cwd, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + WAIT
            for port in ports:
                while not (udp_bound(port) if udp else tcp_open(port)):
                    if process.poll() is not None:
                        raise Failure(f"{name} exited with status {process.returncode}: {output(log)}")
                    if time.monotonic() > deadline:
                        raise Failure(f"{name} did not listen on port {port} within {WAIT:.0f} s")
                    time.sleep(0.02)
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=WAIT)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            log.close()

    def run(self, name, expect, cwd=ROOT, retry=False):
        """Run a program to completion; with retry, try again while its server may still be starting."""
        deadline = time.monotonic() + WAIT
        while True:
            try:
                result = subprocess.run([str(self.binary(name))], cwd=cwd, capture_output=True, text=True,
                                        errors="replace", timeout=RUN)
            except subprocess.TimeoutExpired:
                raise Failure(f"{name} did not finish within {RUN:.0f} s")
            if result.returncode == 0 and expect in result.stdout:
                return
            if not retry or time.monotonic() > deadline:
                raise Failure(f"{name} exited with status {result.returncode}; expected {expect!r} in its output, "
                              f"got {(result.stdout + result.stderr).strip()!r}")
            time.sleep(0.1)


def output(log):
    log.seek(0)
    return log.read().decode(errors="replace").strip()[-2000:]


def tcp_open(port):
    with contextlib.suppress(OSError), socket.create_connection((LOOPBACK, port), timeout=0.5):
        return True
    return False


def udp_bound(port):
    """True when another socket holds the UDP port: PACE binds without SO_REUSEADDR, so a second bind fails."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        try:
            probe.bind((LOOPBACK, port))
        except OSError as error:
            if error.errno in (errno.EADDRINUSE, getattr(errno, "WSAEADDRINUSE", errno.EADDRINUSE), errno.EACCES):
                return True
            raise
    return False


def exchange(port, data, prefix=b""):
    """Send raw bytes on a new TCP connection and read until the peer closes."""
    with socket.create_connection((LOOPBACK, port), timeout=WAIT) as connection:
        connection.sendall(prefix + data)
        chunks = []
        while chunk := connection.recv(65536):
            chunks.append(chunk)
    return b"".join(chunks)


def request(port, method, path, data=b"", host=None, prefix=b""):
    """One HTTP/1.1 request with Connection: close; returns (status, headers, body)."""
    head = f"{method} {path} HTTP/1.1\r\nHost: {host or f'{LOOPBACK}:{port}'}\r\nConnection: close\r\n"
    if data:
        head += f"Content-Length: {len(data)}\r\n"
    reply = exchange(port, head.encode() + b"\r\n" + data, prefix)
    head, _, payload = reply.partition(b"\r\n\r\n")
    lines = head.decode(errors="replace").split("\r\n")
    try:
        status = int(lines[0].split()[1])
    except (IndexError, ValueError):
        raise Failure(f"no HTTP response from port {port}: {reply[:200]!r}")
    headers = {}
    for line in lines[1:]:
        name, _, value = line.partition(":")
        headers[name.strip().lower()] = value.strip()
    return status, headers, payload


def expect(port, method, path, status, text=None, **options):
    got_status, headers, body = request(port, method, path, **options)
    if got_status != status or (text is not None and text.encode() not in body):
        raise Failure(f"{method} {path} on port {port}: expected {status} {text!r}, got {got_status} {body[:200]!r}")
    return headers


def proxy_v2_header(source_port, destination_port):
    """A PROXY protocol v2 header for a TCP/IPv4 connection from and to 127.0.0.1, as HAProxy sends it."""
    addresses = socket.inet_aton(LOOPBACK) * 2 + struct.pack("!HH", source_port, destination_port)
    return b"\r\n\r\n\x00\r\nQUIT\n" + bytes([0x21, 0x11]) + struct.pack("!H", len(addresses)) + addresses


@contextlib.contextmanager
def http_origin(port, text, *, path=None):
    """A plain HTTP origin, optionally restricted to one request target."""

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if path is not None and self.path != path:
                self.send_error(404)
                return
            body = text.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *arguments):
            pass

    if tcp_open(port):
        raise Failure(f"port {port} is already in use; the test origin needs it")
    server = http.server.ThreadingHTTPServer((LOOPBACK, port), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        yield
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def finished(process, name):
    try:
        status = process.wait(timeout=WAIT)
    except subprocess.TimeoutExpired:
        raise Failure(f"{name} did not exit after its one connection")
    if status != 0:
        raise Failure(f"{name} exited with status {status}")


def readme(runner):
    with runner.server("chapter00_readme_server", [8080]):
        expect(8080, "GET", "/hello", 200, "Hello from PACE\n")
        runner.run("chapter00_readme_client", "200 Hello from PACE")


def chapters_1_and_2(runner):
    with runner.server("chapter01_hello", [8080]):
        expect(8080, "GET", "/health", 200, "ok\n")
        expect(8080, "POST", "/echo", 200, "hello", data=b"hello")
        runner.run("chapter02_client", "200 ok")


def chapter_3(runner):
    with runner.server("chapter03_server", [8080]):
        expect(8080, "GET", "/health?probe=1", 200, "ok\n")
        headers = expect(8080, "POST", "/echo", 200, "hello", data=b"hello")
        if headers.get("content-type") != "application/octet-stream":
            raise Failure(f"/echo answered with Content-Type {headers.get('content-type')!r}")
        expect(8080, "GET", "/slow", 200, "done\n")
        expect(8080, "GET", "/proxy", 200, "upstream said: ok\n")
        expect(8080, "GET", "/missing", 404)
        expect(8080, "POST", "/health", 405)


def chapter_4(runner):
    runner.run("chapter04_tasks", "Hello, PACE")


def chapter_5(runner):
    with runner.server("chapter05_tcp_server", [9090]):
        runner.run("chapter05_tcp_client", "ping")
        runner.run("chapter05_tcp_client", "ping")


def chapter_6(runner):
    with runner.server("chapter06_udp_server", [9091], udp=True):
        runner.run("chapter06_udp_client", "Hello, UDP!", retry=True)


def chapter_8(runner):
    runner.run("chapter08_workers", "Both workers finished")


def chapter_18(runner):
    runner.run("chapter18_profiles", "balanced")


def chapter_9(runner):
    runner.run("chapter09_shutdown", "Cancelled and drained")


def chapter_10(runner):
    runner.run("chapter10_resolve", "127.0.0.1")


def one_connection(runner, server, client, port, text, udp=False):
    """Start a server that serves one connection, then run its client; the server must exit cleanly."""
    runner.binary(client)
    if udp:
        # The client exits right after its request, but its one-shot HTTP/3 call returns only once the QUIC
        # CONNECTION_CLOSE has been written: the server sees the end and exits well before its 30-second idle timeout.
        with runner.server(server, [port], udp=True) as process:
            runner.run(client, text)
            finished(process, server)
        return
    # Probing a one-connection TCP server would use up its connection: retry the client while it is refused.
    if tcp_open(port):
        raise Failure(f"port {port} is already in use; {server} needs it")
    log = tempfile.TemporaryFile()
    process = subprocess.Popen([str(runner.binary(server))], cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
    try:
        runner.run(client, text, retry=True)
        finished(process, server)
    except Failure as failure:
        raise Failure(f"{failure}; {server} printed {output(log)!r}")
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        log.close()


def chapter_11(runner):
    one_connection(runner, "chapter11_ws_server", "chapter11_ws_client", 9092, "Hello from PACE")


def chapter_12(runner):
    one_connection(runner, "chapter12_h2_server", "chapter12_h2_client", 9093, "200 ok")


def chapter_13(runner):
    one_connection(runner, "chapter13_h3_server", "chapter13_h3_client", 9094, "200 ok", udp=True)


def chapter_17(runner):
    one_connection(runner, "chapter17_wt_server", "chapter17_wt_client", 9095, "Hello over WebTransport", udp=True)


def chapter_14(runner):
    with tempfile.TemporaryDirectory() as directory:
        public = pathlib.Path(directory) / "public"
        public.mkdir()
        (public / "index.html").write_text("<h1>Hello from PACE</h1>\n", encoding="utf-8")
        with runner.server("chapter14_gateway", [8080], cwd=directory):
            expect(8080, "GET", "/", 200, "<h1>Hello from PACE</h1>")
            expect(8080, "GET", "/index.html", 200, "<h1>Hello from PACE</h1>")
    with runner.server("chapter14_api", [9000]):
        expect(9000, "GET", "/hello", 200, "hello from the API\n")


def chapter_15(runner):
    runner.binary("chapter15_socks5_client")
    with http_origin(8080, "origin ok\n"), runner.server("chapter15_socks5_server", [1080]):
        runner.run("chapter15_socks5_client", "")


def chapter_16(runner):
    with http_origin(9000, "origin ok\n"), runner.server("chapter16_edge", [8080, 8081]):
        header = proxy_v2_header(50000, 8000)
        expect(8080, "GET", "/", 200, "origin ok\n", host="api.example.test:8000", prefix=header)
        expect(8080, "GET", "/", 404, "No virtual host matched", host="other.example.test:8000", prefix=header)
        with socket.create_connection((LOOPBACK, 8081), timeout=WAIT) as tunnel:
            tunnel.sendall(b"CONNECT 127.0.0.1:9000 HTTP/1.1\r\nHost: 127.0.0.1:9000\r\n\r\n")
            head = b""
            while b"\r\n\r\n" not in head:
                chunk = tunnel.recv(1)
                if not chunk:
                    break
                head += chunk
            if not head.startswith(b"HTTP/1.1 200"):
                raise Failure(f"CONNECT through port 8081 answered {head[:100]!r}")
            tunnel.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1:9000\r\nConnection: close\r\n\r\n")
            reply = b""
            while chunk := tunnel.recv(65536):
                reply += chunk
            if not reply.startswith(b"HTTP/1.") or b"origin ok" not in reply:
                raise Failure(f"the CONNECT tunnel did not reach the origin: {reply[:200]!r}")


def chapter_19(runner):
    runner.binary("chapter19_gateway")
    with tempfile.TemporaryDirectory() as directory:
        public = pathlib.Path(directory) / "public"
        public.mkdir()
        (public / "index.html").write_text("static page\n", encoding="utf-8")
        with runner.server("chapter19_gateway", [8080], cwd=directory):
            with http_origin(9001, "origin page\n", path="/index.html?q=1"):
                expect(8080, "GET", "/files/index.html", 200, "static page\n", host="localhost")
                expect(8080, "GET", "/api/index.html?q=1", 200, "origin page\n", host="localhost")
                expect(8080, "GET", "/files/index.html", 404, host="other.invalid")
            expect(8080, "GET", "/healthz", 200, "ok\n", host="localhost")


CHECKS = [
    ("README example", readme),
    ("1-2. HTTP server and client", chapters_1_and_2),
    ("3. HTTP server routes", chapter_3),
    ("4. Tasks and timers", chapter_4),
    ("5. TCP", chapter_5),
    ("6. UDP", chapter_6),
    ("8. Workers", chapter_8),
    ("9. Shutdown", chapter_9),
    ("10. DNS", chapter_10),
    ("11. WebSocket", chapter_11),
    ("12. HTTP/2", chapter_12),
    ("13. HTTP/3", chapter_13),
    ("14. Static files and an API", chapter_14),
    ("15. SOCKS5", chapter_15),
    ("16. Edge gateway", chapter_16),
    ("17. WebTransport", chapter_17),
    ("18. Resource profiles", chapter_18),
    ("19. Gateway on a named site", chapter_19),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", type=pathlib.Path, required=True, help="the configured xmake build directory")
    args = parser.parse_args()
    runner = Runner(args.build_dir.resolve())
    if not runner.binaries:
        print(f"no tutorial programs under {args.build_dir}; configure with --examples=y and build first")
        return 1
    failures = 0
    for title, check in CHECKS:
        start = time.monotonic()
        try:
            check(runner)
            status = "passed"
        except Skip as skip:
            status = f"skipped: {skip}"
        except (Failure, OSError) as failure:
            status = f"FAILED: {failure}"
            failures += 1
        print(f"{title:<32} {time.monotonic() - start:6.2f} s  {status}", flush=True)
    for name, reason in NOT_RUN.items():
        if name in runner.binaries:
            print(f"{name:<32} {'':>6}    built, not run: {reason}")
    print(f"{len(CHECKS)} tutorial checks, {failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
