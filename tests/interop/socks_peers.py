"""Exercise both roles on loopback. --linux also runs Dante, 3proxy and the fixture KDC."""
import argparse
import contextlib
import http.server
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time

import socks


class Origin(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b"pace-socks\n")

    def log_message(self, *args):
        pass


@contextlib.contextmanager
def process(args, **kwargs):
    proc = subprocess.Popen(args, **kwargs)
    try:
        yield proc
    finally:
        proc.terminate()
        try:
            proc.wait(5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def free_port(host="127.0.0.1"):
    with socket.socket() as sock:
        sock.bind((host, 0))
        return sock.getsockname()[1]


def external_clients(peer, go, origin):
    env = dict(os.environ, no_proxy=".example:443,10.0.0.0/8", all_proxy="socks5://localhost:1",
               https_proxy="http://localhost:2")
    subprocess.run([peer, "environment"], env=env, check=True, timeout=10)
    with process([peer, "server"], stdout=subprocess.PIPE, text=True) as server:
        port = int(server.stdout.readline())
        proxy = f"127.0.0.1:{port}"
        for mode in ("--socks5", "--socks5-hostname"):
            body = subprocess.check_output(["curl", "-4", "-fsS", "--max-time", "10", "--noproxy", "",
                                            mode, proxy, f"http://localhost:{origin}/"])
            assert body == b"pace-socks\n", mode
        subprocess.run([go, proxy, f"localhost:{origin}"], check=True, timeout=15)
        with socks.socksocket() as client:
            client.settimeout(10)
            client.set_proxy(socks.SOCKS5, "127.0.0.1", port, rdns=True)
            client.connect(("localhost", origin))
            client.sendall(b"GET / HTTP/1.0\r\nHost: localhost\r\n\r\n")
            with client.makefile("rb") as response:
                assert response.read().endswith(b"pace-socks\n")
        print("curl (both DNS modes), Go x/net/proxy and PySocks passed", flush=True)


def check_server(args, port, peer, origin, commands, *level, host="127.0.0.1"):
    with process(args) as proc:
        for attempt in range(100):
            if proc.poll() is not None:
                raise RuntimeError(f"{args[0]} exited with {proc.returncode}")
            try:
                with socket.create_connection((host, port), timeout=.2):
                    break
            except OSError:
                time.sleep(.05)
        else:
            raise RuntimeError(f"{args[0]} did not listen on {host}:{port}")
        subprocess.run([peer, "client", host, str(port), str(origin), commands, *level], check=True, timeout=30)


def linux_peers(peer, origin, root, doctest=None):
    port = free_port()
    config = root / "3proxy.cfg"
    config.write_text(f"auth none\nallow *\nsocks -p{port} -i127.0.0.1 -e127.0.0.1\n")
    check_server(["3proxy", config], port, peer, origin, "connect")

    dante(peer, origin, root, doctest=doctest)


def dante(peer, origin, root, sspi=None, doctest=None, host="127.0.0.1", client="127.0.0.1"):
    import pwd

    port = free_port(host)
    config = root / "danted.conf"
    user = pwd.getpwuid(os.geteuid()).pw_name
    server = ["sockd", "-f", config, "-p", root / "sockd.pid"]
    base = f"""logoutput: stderr
internal: {host} port = {port}
external: {host}
user.privileged: {user}
user.unprivileged: {"nobody" if os.geteuid() == 0 else user}
clientmethod: none
"""
    # Dante checks BIND against its own listening endpoint and BIND replies against the client.
    rules = f"""
socks pass {{ from: {client}/32 to: {host}/32 command: connect bind }}
socks pass {{ from: {client}/32 to: {client}/32 command: udpassociate bindreply udpreply }}
"""
    # Dante requires global options before rules. Permit the Linux-side readiness probe in both modes.
    probe_rule = f"client pass {{ from: {host}/32 to: {host}/32 }}\n" if host != client else ""
    config.write_text(base + "socksmethod: none\n" + probe_rule
                      + f"client pass {{ from: {client}/32 to: {host}/32 }}\n" + rules)
    check_server(server, port, peer, origin, "all", host=host)

    with kdc(root, free_port(host), host) as keytab:
        if sspi:
            sspi_login(sspi, root)
        for level, enctype in enumerate(["clear", "integrity", "confidentiality"]):
            config.write_text(base + "socksmethod: gssapi\n" + probe_rule + f"""client pass {{
    from: {client}/32 to: {host}/32
    gssapi.keytab: FILE:{keytab}
    gssapi.servicename: socks/localhost@PACE.TEST
    gssapi.enctype: {enctype}
}}
""" + rules)
            commands = "reorder" if sspi and level else "all"
            check_server(server, port, peer, origin, commands, str(level), host=host)
            print(f"Dante {enctype}: CONNECT, BIND and UDP passed", flush=True)
        if not sspi:
            gss_server(peer, origin, doctest)


def sspi_login(kinit, root):
    # Request just the fixture service ticket in the current Windows logon session.
    # The shared directory gives the Windows MIT client access to its profile and keytab.
    with tempfile.TemporaryDirectory(dir="build") as shared:
        shared = Path(shared).resolve()
        conf = shared / "krb5.ini"
        conf.write_bytes((root / "krb5.conf").read_bytes())
        keytab = shared / "client.keytab"
        subprocess.run(["kadmin.local", "ktadd", "-k", keytab, "-norandkey", "client"], check=True)
        win_keytab = subprocess.check_output(["wslpath", "-w", keytab], text=True).strip()
        env = dict(os.environ, KRB5_CONFIG=str(conf))
        env["WSLENV"] = ":".join(filter(None, [env.get("WSLENV"), "KRB5_CONFIG/pw"]))
        subprocess.run([kinit, "-c", "MSLSA:", "-k", "-t", win_keytab, "-l", "5m",
                        "-S", "socks/localhost@PACE.TEST", "client@PACE.TEST"], env=env, check=True)


def gss_server(peer, origin, doctest=None):
    for level in range(4):
        with process([peer, "server", str(level)], stdout=subprocess.PIPE, text=True) as proc:
            port = int(proc.stdout.readline())
            subprocess.run([peer, "client", "127.0.0.1", str(port), str(origin), "fragments", str(level)],
                           check=True, timeout=30)
            print(f"GSS protection {level}: CONNECT, BIND and UDP passed", flush=True)
    if doctest:
        subprocess.run([doctest.resolve(), "--test-case=Kerberos*"],
                       env=dict(os.environ, PACE_TEST_KERBEROS="1"), check=True, timeout=30)


@contextlib.contextmanager
def kdc(root, port, host="127.0.0.1"):
    # Dante formats the authenticated name after dropping privileges. MIT GSS
    # reopens the profile then, so the worker needs access to it as well.
    root.chmod(0o711)
    private = root / "kerberos"
    private.mkdir(mode=0o700)
    keytab = private / "service.keytab"
    conf = root / "krb5.conf"
    conf.write_text(f"""[libdefaults]
 default_realm = PACE.TEST
 dns_lookup_kdc = false
 dns_canonicalize_hostname = false
 # Preserve socks/localhost even when the runner has a DNS search suffix.
 qualify_shortname = ""
 rdns = false
[realms]
 PACE.TEST = {{
  kdc = {host}:{port}
  database_name = {private}/principal
  key_stash_file = {private}/stash
 }}
[kdcdefaults]
 kdc_ports = {port}
 kdc_tcp_ports = {port}
""")
    conf.chmod(0o644)
    os.environ.update(KRB5_CONFIG=str(conf), KRB5_KDC_PROFILE=str(conf),
                      KRB5_KTNAME=f"FILE:{keytab}", KRB5CCNAME=f"FILE:{private}/ccache")
    subprocess.run(["kdb5_util", "create", "-s", "-P", "fixture-master"], check=True)
    for query in ["addprinc -pw fixture-client client", "addprinc -randkey socks/localhost",
                  f"ktadd -k {keytab} socks/localhost"]:
        subprocess.run(["kadmin.local", "-q", query], check=True)
    with process(["krb5kdc", "-n"]):
        for attempt in range(30):
            result = subprocess.run(["kinit", "client@PACE.TEST"], input=b"fixture-client\n")
            if result.returncode == 0:
                break
            time.sleep(.1)
        result.check_returncode()
        yield keytab


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("peer", type=Path)
    parser.add_argument("go", type=Path, nargs="?")
    parser.add_argument("--sspi", type=Path, metavar="WINDOWS_KINIT")
    parser.add_argument("--listen-host", default="127.0.0.1")
    parser.add_argument("--client-host", default="127.0.0.1")
    parser.add_argument("--linux", action="store_true")
    parser.add_argument("--gss", action="store_true")
    parser.add_argument("--doctest", type=Path)
    args = parser.parse_args()
    with http.server.ThreadingHTTPServer((args.listen_host, 0), Origin) as origin:
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        try:
            port = origin.server_port
            if not args.sspi:
                external_clients(args.peer.resolve(), args.go.resolve(), port)
            with tempfile.TemporaryDirectory() as tmp:
                if args.sspi:
                    dante(args.peer.resolve(), port, Path(tmp), sspi=args.sspi,
                          host=args.listen_host, client=args.client_host)
                elif args.linux:
                    linux_peers(args.peer.resolve(), port, Path(tmp), args.doctest)
                elif args.gss:
                    with kdc(Path(tmp), free_port()):
                        gss_server(args.peer.resolve(), port, args.doctest)
        finally:
            origin.shutdown()


if __name__ == "__main__":
    main()
