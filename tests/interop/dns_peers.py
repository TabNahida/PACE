"""Test PACE DNS transports against private Unbound, Knot Resolver and CoreDNS peers."""

import argparse
from contextlib import ExitStack, contextmanager
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import time

CERTS = Path(__file__).resolve().parents[1] / "certs"
HOST = "127.0.0.1"


def free_ports(count):
    # Reserve the UDP side to avoid reusing any TCP port selected for this suite.
    with ExitStack() as reservation:
        ports = []
        while len(ports) < count:
            with socket.socket() as tcp:
                tcp.bind((HOST, 0))
                udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                try:
                    udp.bind(tcp.getsockname())
                except OSError:
                    udp.close()
                    continue
                reservation.enter_context(udp)
                ports.append(udp.getsockname()[1])
        return ports


def await_listener(proc, port):
    end = time.monotonic() + 8
    while proc.poll() is None and time.monotonic() < end:
        try:
            with socket.create_connection((HOST, port), timeout=0.1):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"peer failed to listen on port {port}")


@contextmanager
def peer(command, directory, *ports):
    with tempfile.TemporaryFile(mode="w+") as log:
        proc = subprocess.Popen(command, cwd=directory, stdout=log, stderr=log)
        try:
            for port in ports:
                await_listener(proc, port)
            yield
        except Exception:
            log.seek(0)
            print(f"{command[0]} peer log:\n{log.read()}", flush=True)
            raise
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def check_udp_truncation(port):
    # Request the same record type and EDNS size as PACE. The full RRset only fits over TCP.
    header = struct.pack("!6H", 1234, 0x0100, 1, 0, 0, 1)
    query = header + b"\x04bulk\x04pace\x04test\x00" + struct.pack("!2H", 1, 1)
    query += struct.pack("!BHHIH", 0, 41, 1232, 0, 0)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(5)
        sock.connect((HOST, port))
        sock.send(query)
        reply = sock.recv(65535)
    if len(reply) < 12 or struct.unpack_from("!HH", reply)[0] != 1234 or not reply[2] & 0x02:
        raise RuntimeError(f"large response from port {port} did not set TC on UDP")


def check(client, name, plain, tls):
    for mode, port in (("udp", plain), ("tcp", plain), ("dot", tls)):
        if mode == "udp":
            check_udp_truncation(port)
        command = [client, f"{HOST}:{port}", mode]
        if mode == "dot":
            command.append(str(CERTS / "ca.pem"))
        subprocess.run(command, check=True, timeout=15)
        if mode == "dot":
            command[2] = "dot-bad-name"
            subprocess.run(command, check=True, timeout=6)
        bulk = "TC fallback" if mode == "udp" else "large RRset"
        print(f"PASS {name} {mode} (A, {bulk}, NXDOMAIN, SERVFAIL, CNAME, HTTPS)", flush=True)


def coredns_config(root, plain, tls, chain, key, encrypted=()):
    (root / "zone").write_text(
        "$ORIGIN pace.test.\n"
        "$TTL 60\n"
        "@ IN SOA ns hostmaster 1 3600 600 86400 60\n"
        "@ IN NS ns\n"
        "ns IN A 127.0.0.1\n"
        "peer IN A 192.0.2.42\n"
        "alias IN CNAME middle\n"
        "middle IN CNAME peer\n"
        'service IN HTTPS 1 . alpn="h2,h3" port=8443\n'
        + "".join(f"bulk IN A 192.0.2.{i}\n" for i in range(1, 101))
    )
    body = (
        f"    bind {HOST}\n"
        "    template IN A pace.test. {\n"
        "        match ^failure[.]pace[.]test[.]$\n"
        "        rcode SERVFAIL\n"
        "        fallthrough\n"
        "    }\n"
        "    file zone\n"
    )
    config = root / "Corefile"
    config.write_text(
        f"dns://pace.test:{plain} {{\n{body}}}\n"
        f'tls://pace.test:{tls} {{\n    tls "{chain}" "{key}"\n{body}}}\n'
        + "".join(
            f'{scheme}://pace.test:{port} {{\n    tls "{chain}" "{key}"\n{body}}}\n'
            for scheme, port in zip(("https", "https3", "quic"), encrypted)
        )
    )
    return config


def check_encrypted(client, ports):
    doh, doh3, doq = ports
    for mode, port in (
        ("doh-get", doh), ("doh-post", doh), ("doh-bad-name", doh), ("doh-opportunistic", doh),
        ("doh3", doh3), ("doq", doq), ("doq-bad-name", doq), ("doq-opportunistic", doq),
    ):
        subprocess.run([client, f"{HOST}:{port}", mode, str(CERTS / "ca.pem")], check=True, timeout=15)
        print(f"PASS CoreDNS {mode}", flush=True)


def unbound_config(root, plain, tls, authority, chain, key):
    config = root / "unbound.conf"
    config.write_text(
        f"""server:
    interface: {HOST}@{plain}
    interface: {HOST}@{tls}
    tls-port: {tls}
    tls-service-key: "{key}"
    tls-service-pem: "{chain}"
    chroot: ""
    username: ""
    pidfile: ""
    use-syslog: no
    directory: "{root}"
    do-not-query-localhost: no
    local-zone: "test." nodefault
    domain-insecure: "pace.test."
forward-zone:
    name: "pace.test."
    forward-addr: {HOST}@{authority}
"""
    )
    return config


def knot_config(root, plain, tls, authority, chain, key):
    config = root / "kresd.conf"
    config.write_text(
        f"net.listen('{HOST}', {plain})\n"
        f"net.listen('{HOST}', {tls}, {{kind = 'tls'}})\n"
        f"net.tls('{chain}', '{key}')\n"
        # Match before Knot's built-in .test policy and forward only to the fixture.
        f"policy.add(policy.suffix(policy.STUB('{HOST}@{authority}'), {{todname('pace.test.')}}))\n"
    )
    return config


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path)
    for binary in ["unbound", "kresd", "coredns"]:
        parser.add_argument(f"--{binary}", default=shutil.which(binary) or binary)
    parser.add_argument("--encrypted", action="store_true", help="exercise CoreDNS DoH (H2/H3) and DoQ")
    parser.add_argument("--coredns-only", action="store_true", help="skip Unbound and Knot Resolver")
    args = parser.parse_args()
    client = args.client.resolve()

    with tempfile.TemporaryDirectory(prefix="pace-dns-") as tmp:
        root = Path(tmp)
        key = root / "localhost-key.pem"
        chain = root / "localhost-chain.pem"
        for fixture in (key, chain):
            shutil.copyfile(CERTS / fixture.name, fixture)
        # Allocate all ports in one pass to keep TCP and UDP fixtures distinct.
        ports = free_ports(9 if args.encrypted else 6)
        authority, core_tls, unbound, unbound_tls, knot, knot_tls = ports[:6]
        encrypted = ports[6:]
        corefile = coredns_config(root, authority, core_tls, chain, key, encrypted)
        with peer([args.coredns, "-conf", str(corefile)], root, authority, core_tls, *encrypted[:1]):
            check(client, "CoreDNS", authority, core_tls)
            if encrypted:
                check_encrypted(client, encrypted)
            if args.coredns_only:
                return
            config = unbound_config(root, unbound, unbound_tls, authority, chain, key)
            with peer([args.unbound, "-d", "-c", str(config)], root, unbound, unbound_tls):
                check(client, "Unbound", unbound, unbound_tls)
            config = knot_config(root, knot, knot_tls, authority, chain, key)
            with peer([args.kresd, "-n", "-c", str(config), str(root)], root, knot, knot_tls):
                check(client, "Knot Resolver", knot, knot_tls)


if __name__ == "__main__":
    main()
