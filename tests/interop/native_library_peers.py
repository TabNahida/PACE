"""Exercise BoringSSL, NSS utilities and rustls-ffi example programs against native PACE TLS on loopback."""
import argparse
import base64
import json
import os
import pty
import select
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from contextlib import contextmanager

ROOT = Path(__file__).resolve().parents[2]
CERTS = ROOT / "tests/certs"


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=15, **kwargs)


@contextmanager
def server(*args, **kwargs):
    proc = subprocess.Popen(args, **kwargs)
    try:
        yield proc
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def wait_port(port, process):
    for _ in range(100):
        if process.poll() is not None:
            raise RuntimeError("peer server exited during startup")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=.1):
                return
        except OSError:
            time.sleep(.025)
    raise TimeoutError("peer server never listened")


def check_boringssl(build, bssl, ports, configs, tmp):
    result = run(bssl, "client", "-connect", f"127.0.0.1:{ports['native_ech_https']}",
                 "-server-name", "localhost", "-root-certs", CERTS / "ca.pem", "-ech-config-list", configs,
                 "-alpn-protos", "http/1.1", input=b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                 stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if b"hello from PACE" not in result.stdout:
        raise RuntimeError("BoringSSL client did not receive PACE's ECH response")
    config_list, config, key = (tmp / name for name in ("boring-list", "boring-config", "boring-key"))
    run(bssl, "generate-ech", "-out-ech-config-list", config_list, "-out-ech-config", config,
        "-out-private-key", key, "-public-name", "public.example", "-config-id", "1")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    with server(bssl, "server", "-accept", str(port), "-www", "-loop", "-cert", CERTS / "localhost.pem",
                "-key", CERTS / "localhost-key.pem", "-ech-key", key, "-ech-config", config) as proc:
        wait_port(port, proc)
        run(build / "pace_native_tls_client", "127.0.0.1", str(port), "localhost", CERTS / "ca.pem", config_list)


def check_rustls(build, client, server_exe, ports, configs):
    suites = ("TLS13_AES_128_GCM_SHA256", "TLS13_AES_256_GCM_SHA384",
              "TLS13_CHACHA20_POLY1305_SHA256", "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256",
              "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384", "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256")
    for suite in suites:
        env = dict(os.environ, CA_FILE=str(CERTS / "ca.pem"), RUSTLS_CIPHERSUITE=suite)
        endpoints = ["native_https"]
        if suite.startswith("TLS13"):
            endpoints.append({"TLS13_AES_128_GCM_SHA256":"native_ech_aes128","TLS13_AES_256_GCM_SHA384":"native_ech_aes256","TLS13_CHACHA20_POLY1305_SHA256":"native_ech_chacha"}[suite])
        for endpoint in endpoints:
            client_env = env.copy()
            if endpoint.startswith("native_ech_"):
                client_env.pop("RUSTLS_CIPHERSUITE")
                client_env["ECH_CONFIG_LIST"] = str(configs)
            response = run(client, "localhost", str(ports[endpoint]), "/", "2", env=client_env,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if b"handshake kind: resumed" not in response.stderr:
                raise RuntimeError(f"rustls did not resume {suite} {endpoint}: {response.stderr.decode()}")
            if b"hello from PACE" not in response.stdout:
                raise RuntimeError(f"rustls failed to exchange application data: {suite} {endpoint}")
        # Upstream's example binds port 8443 and accepts a single cipher via the environment.
        with server(server_exe, CERTS / "localhost.pem", CERTS / "localhost-key.pem",env=env) as proc:
            wait_port(8443,proc)
            run(build / "pace_native_tls_client","127.0.0.1","8443","localhost",CERTS / "ca.pem")


def check_nss(build, binaries, ports, configs, tmp, openssl):
    db = tmp / "nss"
    db.mkdir()
    store = "sql:" + str(db)
    run(binaries / "certutil", "-N", "-d", store, "--empty-password")
    run(binaries / "certutil", "-A", "-d", store, "-n", "ca", "-t", "CT,,", "-i", CERTS / "ca.pem")
    bundle = tmp / "loopback.p12"
    run(openssl, "pkcs12", "-export", "-in", CERTS / "localhost.pem", "-inkey", CERTS / "localhost-key.pem",
        "-name", "localhost", "-passout", "pass:fixture", "-out", bundle)
    run(binaries / "pk12util", "-i", bundle, "-d", store, "-W", "fixture", "-K", "")
    for version, suites in (("tls1.2", ("c02b", "c02c", "cca9")), ("tls1.3", ("1301", "1302", "1303"))):
        for suite in suites:
            restriction = ["-V", f"{version}:{version}", "-c", ":" + suite]
            request = tmp / "request.http"
            request.write_bytes(b"GET / HTTP/1.0\r\nHost: localhost\r\n\r\n")
            result = run(binaries / "tstclnt", "-4", "-h", "localhost", "-p", str(ports["native_https"]),
                         "-d", store, *restriction, "-A", request, stdout=subprocess.PIPE)
            if b"hello from PACE" not in result.stdout:
                raise RuntimeError(f"NSS client did not receive HTTP response for {suite}")
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            with server(binaries / "selfserv", "-d", store, "-p", str(port), "-e", "localhost",
                        "-w", "", *restriction) as proc:
                wait_port(port, proc)
                run(build / "pace_native_tls_client", "127.0.0.1", str(port), "localhost", CERTS / "ca.pem")
    ech = configs.read_bytes()
    run(binaries / "tstclnt", "-4", "-h", "localhost", "-p", str(ports["native_ech_https"]), "-d", store,
        "-N", base64.b64encode(ech).decode(), "-V", "tls1.3:tls1.3", "-Q")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    # A terminal makes NSS flush its generated ECHConfigList before accepting the client.
    master, slave = pty.openpty()
    try:
        with server(binaries / "selfserv", "-d", store, "-p", str(port), "-e", "localhost", "-w", "",
                    "-V", "tls1.3:tls1.3", "-X", "publicname:public.example", stdout=slave) as proc:
            if not select.select([master], [], [], 5)[0]:
                raise RuntimeError("NSS did not publish an ECHConfigList")
            encoded = os.read(master, 4096).strip()
            nss_config = tmp / "nss-ech.bin"
            nss_config.write_bytes(base64.b64decode(encoded, validate=True))
            wait_port(port, proc)
            run(build / "pace_native_tls_client", "127.0.0.1", str(port), "localhost", CERTS / "ca.pem", nss_config)
    finally:
        os.close(master)
        os.close(slave)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--bssl", type=Path)
    parser.add_argument("--nss-bin", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--rustls-client", type=Path)
    parser.add_argument("--rustls-server", type=Path)
    options = parser.parse_args()
    if bool(options.rustls_client) != bool(options.rustls_server) or not (options.nss_bin or options.rustls_client or options.bssl):
        parser.error("supply --bssl, --nss-bin, or both rustls example binaries")
    build = options.build.resolve()
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        configs = tmp / "ech.bin"
        with server(build / "pace_interop_server", CERTS, configs, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            ports = json.loads(proc.stdout.readline())
            if options.bssl:
                check_boringssl(build, options.bssl, ports, configs, tmp)
            if options.rustls_client:
                check_rustls(build, options.rustls_client, options.rustls_server, ports, configs)
            if options.nss_bin:
                check_nss(build, options.nss_bin, ports, configs, tmp, options.openssl)
