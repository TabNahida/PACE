"""Check the native and ngtcp2 QUIC test peers in both directions."""

import argparse
import selectors
import subprocess
from pathlib import Path


def exchange(server_binary, client_binary, source):
    server = subprocess.Popen([server_binary, "--interop-server"], cwd=source, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(server.stdout, selectors.EVENT_READ)
            if not selector.select(10):
                raise TimeoutError("peer failed to print its port")
        port = server.stdout.readline().strip()
        if not port.isdecimal():
            raise RuntimeError(f"unexpected port: {port}")
        subprocess.run([client_binary, "--interop-client", port], cwd=source, check=True, timeout=45)
        _, error = server.communicate(timeout=15)
        if server.returncode:
            raise RuntimeError(error)
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=Path)
    parser.add_argument("legacy", type=Path)
    args = parser.parse_args()
    native, legacy = args.native.resolve(), args.legacy.resolve()
    exchange(native, legacy, Path.cwd())
    print("ngtcp2 client / native server: passed", flush=True)
    exchange(legacy, native, Path.cwd())
    print("native client / ngtcp2 server: passed", flush=True)


if __name__ == "__main__":
    main()
