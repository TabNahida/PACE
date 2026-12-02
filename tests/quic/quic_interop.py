#!/usr/bin/env python3
"""Run real QUIC exchanges between endpoint processes."""
import argparse
from pathlib import Path
import selectors
import socket
import time
import subprocess


def impaired_transfer(client_binary: Path, server_port: int, server: subprocess.Popen) -> None:
    """Forward a transfer over one loopback UDP socket, delaying and dropping short-header packets."""
    remote = ("127.0.0.1", server_port)
    client = None
    delayed = []
    counts = [0, 0]
    drops = reorders = 0
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as relay:
        relay.bind(("127.0.0.1", 0))
        relay.settimeout(0.002)
        peer = subprocess.Popen([str(client_binary), "--interop-client", str(relay.getsockname()[1])])
        try:
            deadline = time.monotonic() + 30
            while peer.poll() is None:
                if server.poll() not in (None, 0):
                    raise RuntimeError(f"QUIC server exited with {server.returncode}: {server.stderr.read()}")
                now = time.monotonic()
                if now >= deadline:
                    raise TimeoutError(f"QUIC loss simulation timed out for {client_binary}, packets={counts}")
                while delayed and delayed[0][0] <= now:
                    _, data, target = delayed.pop(0)
                    relay.sendto(data, target)
                try:
                    data, sender = relay.recvfrom(65535)
                except socket.timeout:
                    continue
                from_server = sender == remote
                if not from_server:
                    client = sender
                target = client if from_server else remote
                if len(data) > 200 and not (data[0] & 0x80):
                    counts[from_server] += 1
                    ordinal = counts[from_server]
                    if ordinal % 31 == 0:
                        drops += 1
                        continue
                    if ordinal % 13 == 0:
                        delayed.append((now + 0.004, data, target))
                        continue
                    reorders += any(dest == target for _, _, dest in delayed)
                relay.sendto(data, target)
            if peer.returncode or not drops or not reorders:
                raise RuntimeError(f"QUIC impaired transfer exit={peer.returncode}, drops={drops}, reorders={reorders}")
        finally:
            if peer.poll() is None:
                peer.kill()
            peer.wait()


def rebinding_transfer(client_binary: Path, server_port: int, server: subprocess.Popen) -> None:
    """Change only the relay's public UDP port partway through an existing QUIC stream."""
    remote = ("127.0.0.1", server_port)
    client = None
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as inside, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as original, \
         socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as rebound, selectors.DefaultSelector() as ready:
        for port in (inside, original, rebound):
            port.bind(("127.0.0.1", 0))
            ready.register(port, selectors.EVENT_READ)
        outside = original
        large_client_packets = replies_on_new_path = 0
        peer = subprocess.Popen([str(client_binary), "--interop-client", str(inside.getsockname()[1])])
        try:
            deadline = time.monotonic() + 30
            while peer.poll() is None:
                if time.monotonic() >= deadline or server.poll() not in (None, 0):
                    raise RuntimeError(f"QUIC rebinding stalled after {large_client_packets} application packets")
                for key, _ in ready.select(0.02):
                    sock = key.fileobj
                    data, sender = sock.recvfrom(65535)
                    if sock is inside:
                        client = sender
                        if not (data[0] & 0x80) and len(data) > 200:
                            large_client_packets += 1
                            if large_client_packets == 12:
                                outside = rebound
                        outside.sendto(data, remote)
                    elif sock is outside and client and sender == remote:
                        # The original mapping no longer forwards anything once the NAT port changes.
                        inside.sendto(data, client)
                        replies_on_new_path += sock is rebound
            if peer.returncode or outside is original or not replies_on_new_path:
                raise RuntimeError(f"QUIC rebinding failed: exit={peer.returncode}, replies={replies_on_new_path}")
        finally:
            if peer.poll() is None:
                peer.kill()
            peer.wait()


def exchange(server_binary: Path, client_binary: Path, scenario: str, impair: bool = False, rebind: bool = False) -> None:
    server = subprocess.Popen([str(server_binary), f"--{scenario}-server"], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True)
    try:
        with selectors.DefaultSelector() as ready:
            ready.register(server.stdout, selectors.EVENT_READ)
            if not ready.select(timeout=15):
                raise RuntimeError("QUIC interoperability server did not start")
        port = server.stdout.readline().strip()
        if not port.isdecimal():
            raise RuntimeError(f"Invalid server port: {port!r}")
        if rebind:
            rebinding_transfer(client_binary, int(port), server)
        elif impair:
            impaired_transfer(client_binary, int(port), server)
        else:
            subprocess.run([str(client_binary), f"--{scenario}-client", port], check=True, timeout=30)
        output, error = server.communicate(timeout=30)
        if server.returncode:
            raise RuntimeError(f"QUIC server failed: {output}\n{error}")
    except Exception as error:
        if server.poll() is None:
            server.kill()
        output, diagnostic = server.communicate()
        raise RuntimeError(f"QUIC {scenario} exchange failed: {error}\n{output}{diagnostic}") from error


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("first", type=Path)
    parser.add_argument("second", type=Path)
    parser.add_argument("--resumption", action="store_true", help="also exchange and replay a PACE TLS ticket")
    parser.add_argument("--loss", action="store_true", help="drop and reorder packets during the bulk transfer")
    parser.add_argument("--native-reset", action="store_true", help="test stateless reset from the first, native peer")
    parser.add_argument("--rebinding", action="store_true", help="change NAT port during transfer to the first (native) server")
    args = parser.parse_args()
    for scenario in (["interop", "resumption"] if args.resumption else ["interop"]):
        exchange(args.first.resolve(), args.second.resolve(), scenario, args.loss and scenario == "interop")
        exchange(args.second.resolve(), args.first.resolve(), scenario, args.loss and scenario == "interop")
    if args.rebinding:
        exchange(args.first.resolve(), args.second.resolve(), "rebinding", rebind=True)
    if args.native_reset:
        exchange(args.first.resolve(), args.second.resolve(), "reset")
    print(f"QUIC interoperability passed in both directions between {args.first} and {args.second}")


if __name__ == "__main__":
    main()
