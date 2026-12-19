"""Exercise an extracted, trusted bundle in a disposable Linux systemd guest.

Run as root in the guest. The service itself runs with the sample's DynamicUser
and filesystem protections. Never install or enable a persistent unit.
"""
import argparse
import contextlib
import http.client
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time
import unittest

from paced import origin


def systemctl(*args):
    return subprocess.check_output(["systemctl", *args], timeout=55, text=True).strip()


@contextlib.contextmanager
def service(bundle, listen, first, second):
    # A DynamicUser cannot use a binary from a protected home or private /tmp.
    with tempfile.TemporaryDirectory(dir="/opt", prefix="pace-check-") as staging:
        work = Path(staging)
        work.chmod(0o755)
        binary = work / "paced"
        shutil.copyfile(bundle / "paced", binary)
        binary.chmod(0o755)
        config = work / "pace.toml"
        text = (bundle / "pace.toml").read_text()
        for source, address in [(8080, listen), (9001, first), (9002, second)]:
            text = text.replace(f"127.0.0.1:{source}", f"127.0.0.1:{address}")
        config.write_text(text)
        config.chmod(0o644)
        unit = Path("/run/systemd/system") / (work.name + ".service")
        sample = (bundle / "paced.service").read_text()
        expected = Path(__file__).resolve().parents[2] / "apps/paced/paced.service"
        if sample != expected.read_text():
            raise ValueError("test the unit from this checkout")
        contents = sample.replace("/usr/local/bin/paced", str(binary)).replace("/etc/pace/pace.toml", str(config))
        with unit.open("x") as stream:
            stream.write(contents)
        try:
            subprocess.run(["systemd-analyze", "verify", unit], check=True, timeout=30)
            systemctl("daemon-reload")
            systemctl("start", unit.name)
            yield unit.name
        finally:
            try:
                systemctl("stop", unit.name)
            finally:
                unit.unlink()
                systemctl("daemon-reload")


def listening(port):
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=.2):
            return True
    except ConnectionRefusedError:
        return False


class Deployment(unittest.TestCase):
    def wait_for(self, predicate, message):
        for _ in range(200):
            if predicate():
                return
            time.sleep(.02)
        self.fail(message)

    def test_round_robin_and_drain(self):
        with origin() as first, origin() as second:
            with socket.socket() as reserved:
                reserved.bind(("127.0.0.1", 0))
                port = reserved.getsockname()[1]
            origins = {first.server_port, second.server_port}
            with service(BUNDLE, port, first.server_port, second.server_port) as unit:
                self.wait_for(lambda: listening(port), "service failed to listen")
                pid = int(systemctl("show", unit, "-p", "MainPID", "--value"))
                self.assertGreater(pid, 1)
                uid = next(s for s in Path(f"/proc/{pid}/status").read_text().splitlines() if s.startswith("Uid:"))
                self.assertNotIn("0", uid.split()[1:])
                self.assertEqual(systemctl("show", unit, "-p", "NRestarts", "--value"), "0")
                with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=10)) as client:
                    headers = {"Host": "localhost"}
                    peers = []
                    for _ in range(4):
                        client.request("GET", "/api/data?q=test", headers=headers)
                        response = client.getresponse()
                        self.assertEqual(response.status, 200)
                        upstream, connection, path = response.read().split()
                        self.assertEqual(path, b"/api/data?q=test")
                        peers.append((int(upstream), connection))
                    self.assertEqual({p for p, _ in peers[:2]}, origins)
                    self.assertEqual(peers[:2], peers[2:])
                    client.request("GET", "/api/slow", headers=headers)
                    try:
                        self.wait_for(lambda: first.started.is_set() or second.started.is_set(), "origin was idle")
                        systemctl("--no-block", "stop", unit)
                        self.wait_for(lambda: not listening(port), "listener remained open while draining")
                    finally:
                        first.release.set()
                        second.release.set()
                    response = client.getresponse()
                    self.assertEqual(response.status, 200)
                    self.assertTrue(response.read().endswith(b" /api/slow"))
                systemctl("stop", unit)
                self.assertEqual(systemctl("show", unit, "-p", "Result", "--value"), "success")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    BUNDLE = parser.parse_args().bundle.resolve()
    if os.geteuid() != 0 or not Path("/run/systemd/system").is_dir():
        parser.error("requires root in a disposable systemd guest")
    unittest.main(argv=[__file__])
