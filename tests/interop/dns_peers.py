"""Test a PACE DNS client against private Unbound, Knot Resolver and CoreDNS processes."""
import argparse
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

CERTS = Path(__file__).resolve().parents[1] / "certs"


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def check(client, command, directory, port, tls=False):
    with tempfile.TemporaryFile(mode="w+") as log:
        proc = subprocess.Popen(command, cwd=directory, stdout=log, stderr=log)
        try:
            end = time.monotonic() + 8
            while proc.poll() is None and time.monotonic() < end:
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                        break
                except OSError:
                    time.sleep(0.05)
            else:
                log.seek(0)
                raise RuntimeError(f"{command[0]} failed to listen: {log.read()}")
            cmd = [client, f"127.0.0.1:{port}"]
            if tls:
                cmd.extend(["localhost", str(CERTS / "ca.pem")])
            subprocess.run(cmd, check=True, timeout=6)
            if tls:
                cmd[-2] = "wrong.pace.test"
                if subprocess.run(cmd, timeout=6, capture_output=True).returncode != 1:
                    raise RuntimeError("DoT accepted the wrong certificate name")
            print(f"PASS {Path(command[0]).name} {'DoT' if tls else 'UDP'}")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path)
    for binary in ["unbound", "kresd", "coredns"]:
        parser.add_argument(f"--{binary}", default=shutil.which(binary) or binary)
    args = parser.parse_args()
    client = args.client.resolve()
    with tempfile.TemporaryDirectory(prefix="pace-dns-") as tmp:
        root = Path(tmp)
        config = root / "unbound.conf"
        for tls in (False, True):
            port = free_port()
            lines = ["server:", f"  interface: 127.0.0.1@{port}", "  chroot: \"\"",
                     "  username: \"\"", "  pidfile: \"\"", "  use-syslog: no",
                     f'  directory: "{root}"', '  local-zone: "pace.test." static',
                     '  local-data: "peer.pace.test. 60 IN A 192.0.2.42"']
            if tls:
                key = root / "localhost-key.pem"
                chain = root / "localhost-chain.pem"
                shutil.copyfile(CERTS / key.name, key)
                shutil.copyfile(CERTS / chain.name, chain)
                lines += [f"  tls-port: {port}", f'  tls-service-key: "{key}"', f'  tls-service-pem: "{chain}"']
            config.write_text("\n".join(lines) + "\n")
            check(client, [args.unbound, "-d", "-c", str(config)], root, port, tls)
        port = free_port()
        config = root / "kresd.conf"
        # Knot Resolver 5 blocks .test before consulting static hints.
        config.write_text(
            f"net.listen('127.0.0.1', {port})\n"
            "local answer = policy.ANSWER({[kres.type.A] = {rdata = kres.str2ip('192.0.2.42'), ttl = 60}})\n"
            "policy.add(policy.domains(answer, {todname('peer.pace.test.')}))\n"
        )
        check(client, [args.kresd, "-n", "-c", str(config), str(root)], root, port)
        port = free_port()
        config = root / "Corefile"
        config.write_text(f"pace.test:{port} {{\n    bind 127.0.0.1\n"
                          "    hosts {\n        192.0.2.42 peer.pace.test\n    }\n}\n")
        check(client, [args.coredns, "-conf", str(config)], root, port)


if __name__ == "__main__":
    main()
