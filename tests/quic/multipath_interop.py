"""Validate a second QUIC path against a locally built picoquicdemo server."""
import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time


def wait_for_server(server, port):
    # An unsupported version elicits a stateless Version Negotiation packet.
    header = bytes.fromhex("c00a0a0a0a08") + os.urandom(8) + bytes([8]) + os.urandom(8)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.settimeout(0.1)
        deadline = time.monotonic() + 5
        while server.poll() is None and time.monotonic() < deadline:
            probe.sendto(header.ljust(1200, b"\x00"), ("127.0.0.1", int(port)))
            try:
                packet, sender = probe.recvfrom(2048)
            except socket.timeout:
                continue
            if sender[1] == int(port) and packet[1:5] == bytes(4):
                return
    raise RuntimeError(f"picoquic did not answer version negotiation (exit={server.poll()})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native_tests", type=Path)
    parser.add_argument("picoquicdemo", type=Path)
    args = parser.parse_args()
    certs = Path(__file__).resolve().parents[1] / "certs"
    with tempfile.TemporaryDirectory() as directory:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
            udp.bind(("127.0.0.1", 0))
            port = str(udp.getsockname()[1])
        server = subprocess.Popen([args.picoquicdemo.resolve(), "-M", "-p", port,
                                   "-c", str(certs / "localhost.pem"), "-k", str(certs / "localhost-key.pem")],
                                  cwd=directory, stdout=subprocess.DEVNULL)
        try:
            wait_for_server(server, port)
            subprocess.run([args.native_tests.resolve(), "--multipath-client", port], cwd=directory,
                           env={**os.environ, "QLOGDIR": directory}, timeout=20, check=True)
            trace, = Path(directory).glob("*.sqlog")
            _, *events = [json.loads(r) for r in trace.read_bytes().split(b"\x1e") if r]
            assert any(e["name"] == "pace:path_state_updated" and e["data"] == {"path_id": 1, "state": "validated"}
                       for e in events)
            packets = [e for e in events if e["data"].get("header", {}).get("path_id") == 1]
            assert any(e["name"] == "quic:packet_sent" and any(f["frame_type"] == "stream"
                       for f in e["data"]["frames"]) for e in packets)
            for direction, reverse in (("packet_sent", "packet_received"), ("packet_received", "packet_sent")):
                challenges = {f["data"] for e in packets if e["name"] == "quic:" + direction
                              for f in e["data"]["frames"] if f["frame_type"] == "path_challenge"}
                assert any(f["data"] in challenges for e in packets if e["name"] == "quic:" + reverse
                           for f in e["data"]["frames"] if f["frame_type"] == "path_response")
        finally:
            server.terminate()
            server.wait(timeout=5)
    print("PACE and picoquic exchanged matching challenges on path 1 and sent the HQ request on that path")


if __name__ == "__main__":
    main()
