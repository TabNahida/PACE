#!/usr/bin/env python3
"""Exchange an HTTP/3 DATAGRAM with masque-go in both directions."""
import argparse
import selectors
import socket
import subprocess
import threading
from pathlib import Path

CERTS = Path(__file__).resolve().parents[1] / "certs"


def run(server_binary, client_binary, target):
    with subprocess.Popen(
        [server_binary, "server", CERTS, target],
        stdout=subprocess.PIPE,
        text=True,
    ) as server:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(server.stdout, selectors.EVENT_READ)
                if not selector.select(10):
                    raise RuntimeError(f"{server_binary} did not report its listening port")
                port = int(server.stdout.readline().strip())
            subprocess.run(
                [client_binary, "client", CERTS, f"127.0.0.1:{port}", target],
                check=True,
                timeout=10,
            )
            print(f"{client_binary.name} client -> {server_binary.name} proxy: passed", flush=True)
        finally:
            server.terminate()
            server.wait(timeout=10)


def echo(sock, stop):
    sock.settimeout(0.1)
    while not stop.is_set():
        try:
            data, sender = sock.recvfrom(65536)
        except socket.timeout:
            continue
        sock.sendto(data, sender)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pace", type=Path)
    parser.add_argument("go", type=Path)
    args = parser.parse_args()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        target = f"127.0.0.1:{sock.getsockname()[1]}"
        stopped = threading.Event()
        relay = threading.Thread(target=echo, args=(sock, stopped))
        relay.start()
        try:
            run(args.pace.resolve(), args.go.resolve(), target)
            run(args.go.resolve(), args.pace.resolve(), target)
        finally:
            stopped.set()
            relay.join()


if __name__ == "__main__":
    main()
