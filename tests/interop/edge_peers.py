"""Verify PROXY protocol in both directions and gRPC duplex streaming with independent peers."""
import argparse
import contextlib
import http.client
import pathlib
import select
import socket
import subprocess
import tempfile
import time


@contextlib.contextmanager
def peer(command):
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, text=True)
    try:
        yield proc
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)


def port_of(proc):
    if not select.select([proc.stdout], [], [], 10)[0]:
        raise TimeoutError(f"peer {proc.args} did not announce a port")
    return int(proc.stdout.readline().strip())


@contextlib.contextmanager
def haproxy(binary, frontend, backend):
    with socket.socket() as free:
        free.bind(("127.0.0.1", 0))
        port = free.getsockname()[1]
    config = f"""
global
    maxconn 16
defaults
    mode tcp
    timeout connect 3s
    timeout client 3s
    timeout server 3s
frontend edge
    bind 127.0.0.1:{port} {frontend}
{backend}
"""
    with tempfile.TemporaryDirectory(prefix="pace-haproxy-") as tmp:
        path = pathlib.Path(tmp) / "haproxy.cfg"
        path.write_text(config)
        with peer([binary, "-db", "-f", str(path)]) as proc:
            expiry = time.monotonic() + 5
            while True:
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        break
                except OSError:
                    if proc.poll() is not None or time.monotonic() >= expiry:
                        raise
                    time.sleep(0.01)
            yield port


def check_peer(port):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        conn.connect()
        address, local_port = conn.sock.getsockname()
        conn.request("GET", "/")
        reply = conn.getresponse()
        got = reply.read().decode()
        assert (reply.status, got) == (200, f"{address}:{local_port}"), (reply.status, got, local_port)
    finally:
        conn.close()


def verify_proxy(pace, haproxy_binary):
    with peer([pace, "proxy-receiver"]) as receiver:
        upstream = port_of(receiver)
        for mode in ("send-proxy", "send-proxy-v2"):
            config = f"    default_backend pace\nbackend pace\n    server origin 127.0.0.1:{upstream} {mode}"
            with haproxy(haproxy_binary, "", config) as port:
                check_peer(port)
    config = '    mode http\n    http-request return status 200 content-type text/plain lf-string "%[src]:%[src_port]"'
    with haproxy(haproxy_binary, "accept-proxy", config) as port:
        for mode in ("proxy-send-v1", "proxy-send-v2"):
            with peer([pace, mode, str(port)]) as sender:
                check_peer(port_of(sender))
    print("HAProxy interoperability passed for PROXY v1 and v2 in both directions")


def verify_grpc(pace, grpc):
    with peer([pace, "grpc-server"]) as receiver:
        subprocess.run([grpc, "client", f"127.0.0.1:{port_of(receiver)}"], check=True, timeout=10)
    with peer([grpc, "server"]) as receiver:
        subprocess.run([pace, "grpc-client", str(port_of(receiver))], check=True, timeout=10)
    print("grpc-go bidirectional streaming and grpc-status trailers passed in both directions")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pace_peer")
    parser.add_argument("--haproxy")
    parser.add_argument("--grpc")
    args = parser.parse_args()
    if not args.haproxy and not args.grpc:
        parser.error("at least one external peer is required")
    if args.haproxy:
        verify_proxy(args.pace_peer, args.haproxy)
    if args.grpc:
        verify_grpc(args.pace_peer, args.grpc)


if __name__ == "__main__":
    main()
