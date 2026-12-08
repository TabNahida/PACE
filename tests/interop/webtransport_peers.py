#!/usr/bin/env python3
"""Run a WebTransport session between PACE and webtransport-go (tests/interop/webtransport_go).

The PACE client always runs against the webtransport-go server. webtransport-go's client refuses servers that do
not offer the reset_stream_at transport parameter, which PACE's QUIC does not implement yet, so the other direction
runs only with --go-client and a webtransport-go build that skips that check.
"""
import argparse
import selectors
import subprocess
from pathlib import Path

CERTS = Path(__file__).resolve().parents[1] / "certs"


def run(server_binary, client_binary):
    with subprocess.Popen([server_binary, "server", CERTS], stdout=subprocess.PIPE, text=True) as server:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(server.stdout, selectors.EVENT_READ)
                if not selector.select(10):
                    raise RuntimeError(f"{server_binary} did not report its listening port")
                port = int(server.stdout.readline().strip())
            subprocess.run([client_binary, "client", CERTS, f"127.0.0.1:{port}"], check=True, timeout=20)
            if server.wait(timeout=20) != 0:
                raise RuntimeError(f"{server_binary.name} server reported a failed session")
            print(f"{client_binary.name} client -> {server_binary.name} server: passed", flush=True)
        finally:
            if server.poll() is None:
                server.terminate()
                server.wait(timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pace", type=Path)
    parser.add_argument("go", type=Path)
    parser.add_argument("--go-client", action="store_true", help="also run the webtransport-go client")
    args = parser.parse_args()
    run(args.go.resolve(), args.pace.resolve())
    if args.go_client:
        run(args.pace.resolve(), args.go.resolve())


if __name__ == "__main__":
    main()
