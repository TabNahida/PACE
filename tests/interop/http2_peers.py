#!/usr/bin/env python3
"""Verify Go directly and optionally run all HTTP/2 peers in Linux containers."""

import argparse
import contextlib
import json
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CERTS = ROOT / "tests" / "certs"
DOCKER = ["docker", "run", "--rm", "--network", "host"]


@contextlib.contextmanager
def process(command):
    child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        yield child
    finally:
        child.terminate()
        try:
            child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait(timeout=5)


def run(command):
    subprocess.run(command, check=True, timeout=30)


def free_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def wait_port(port, child):
    for _ in range(100):
        if child.poll() is not None:
            raise RuntimeError(f"peer exited with status {child.returncode}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"peer failed to open port {port}")


def go_checks(peer, pace_client, ports, containers):
    command = [str(peer.resolve())]
    ca = str(CERTS / "ca.pem")
    if containers:
        command = [*DOCKER, "-v", f"{peer.resolve()}:/peer:ro", "-v", f"{CERTS}:/certs:ro", "alpine:3.22", "/peer"]
        ca = "/certs/ca.pem"
    run([*command, f"http://127.0.0.1:{ports['h2c']}", ""])
    run([*command, f"https://localhost:{ports['h2']}", ca])
    with process([*command, "serve"]) as go_server:
        address = go_server.stdout.readline().strip()
        if not address.startswith("127.0.0.1:"):
            raise RuntimeError(f"unexpected Go listening address {address!r}")
        run([pace_client, f"http://{address}/", "hello from Go"])
    print("PACE -> Go (h2c): GET passed", flush=True)


def container_checks(pace_client, ports):
    curl = [*DOCKER, "-i", "curlimages/curl:8.12.1", "-fsS", "--max-time", "10", "--http2-prior-knowledge"]
    run([*curl, f"http://127.0.0.1:{ports['h2c']}/"])
    for peer in ("nginx", "h2o"):
        with tempfile.TemporaryDirectory(prefix="pace-h2-") as storage:
            directory = Path(storage)
            port = free_port()
            upstream = f"127.0.0.1:{ports['h2c']}"
            if peer == "nginx":
                (directory / "nginx.conf").write_text(f"""
events {{}}
http {{
    access_log off;
    server {{
        listen 127.0.0.1:{port};
        http2 on;
        location / {{ return 200 "hello from nginx\\n"; }}
        location /echo {{ grpc_pass grpc://{upstream}; }}
    }}
}}
""")
                command = ["nginx:1.28.0", "nginx", "-c", "/fixtures/nginx.conf", "-g", "daemon off;"]
            else:
                (directory / "h2o.yml").write_text(f"""
listen:
  host: 127.0.0.1
  port: {port}
hosts:
  "127.0.0.1:{port}":
    paths:
      "/":
        proxy.http2.ratio: 100
        proxy.http2.force-cleartext: ON
        proxy.reverse.url: "http://{upstream}/"
""")
                command = ["pace-h2o-peer", "-c", "/fixtures/h2o.yml"]
            directory.chmod(0o755)
            uri = f"http://127.0.0.1:{port}"
            with process([*DOCKER, "-v", f"{directory}:/fixtures:ro", *command]) as server:
                wait_port(port, server)
                greeting = "hello from nginx" if peer == "nginx" else "hello from PACE"
                run([pace_client, uri + "/", greeting])
                data = b"PACE interop\0" * 16384
                result = subprocess.run(
                    [*curl, "--data-binary", "@-", uri + "/echo"],
                    input=data, stdout=subprocess.PIPE, check=True, timeout=30,
                )
                if result.stdout != data:
                    raise RuntimeError(f"{peer} did not echo the full body from the HTTP/2 upstream")
            print(f"PACE <-> {peer} (h2c): GET and proxied POST passed", flush=True)


def nghttp2_checks(pace_client, ports):
    port = free_port()
    upstream = ports["h2c"]
    with process(["nghttpx", "--conf=/dev/null", f"--frontend=127.0.0.1,{port};no-tls",
                  f"--backend=127.0.0.1,{upstream};;proto=h2"]) as proxy:
        wait_port(port, proxy)
        run([pace_client, f"http://127.0.0.1:{port}/", "hello from PACE"])
        run(["h2load", "-n", "16", "-c", "2", "-m", "4", f"http://127.0.0.1:{port}/"])
    print("PACE <-> nghttpx and h2load (h2c): passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("go_peer", type=Path)
    parser.add_argument("--containers", action="store_true")
    parser.add_argument("--nghttp2", action="store_true")
    args = parser.parse_args()
    client = str(args.binaries / "pace_http2_client")
    with process([str(args.binaries / "pace_interop_server"), str(CERTS)]) as pace:
        ports = json.loads(pace.stdout.readline())
        go_checks(args.go_peer, client, ports, args.containers)
        if args.nghttp2:
            nghttp2_checks(client, ports)
        if args.containers:
            container_checks(client, ports)


if __name__ == "__main__":
    main()
