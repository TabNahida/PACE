"""Run native TLS external peers using local checkouts and PACE test credentials."""
import argparse
import fnmatch
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BOGO_CASES = (
    "Basic-Server-ECDHE-*-TLS-*", "TLS13-1RTT-*-TLS-*", "TLS13-HelloRetryRequest-*-TLS-*",
    "EarlyData-Client-TLS13", "EarlyData-Server-TLS13", "EarlyData-Reject-Client-TLS13",
    "Basic-Client-TLS-*", "Basic-Server-TLS-*", "TLS-ECH-Server", "TLS-ECH-Server-HelloRetryRequest",
    "TLS-ECH-Server-MinimalClientHelloOuter", "TLS-ECH-Client-Cipher-HKDF-SHA256-AES-128-GCM",
    "TLS-ECH-Client-Cipher-HKDF-SHA256-ChaCha20-Poly1305",
    "TLS-ECH-Client-EarlyData", "TLS-ECH-Server-EarlyData", "TLS-ECH-Client-EarlyDataRejected",
    "KeyUpdate-ToClient", "KeyUpdate-ToServer", "KeyUpdate-Requested",
    *(f"Server-SignDefault-{sig}-{version}" for sig in ("RSA_PSS_SHA256", "RSA_PSS_SHA384")
      for version in ("TLS12", "TLS13")),
)


def run_bogo(build, runner):
    with tempfile.TemporaryDirectory() as temp:
        report = Path(temp) / "bogo.json"
        subprocess.run([
            "go", "test", ".", "-count=1", "-args", "-shim-path", str(build / "pace_bogo_shim"),
            "-shim-config", str(ROOT / "tests/interop/bogo_config.json"), "-test", ";".join(BOGO_CASES),
            "-skip", "*ImplicitHandshake", "-json-output", str(report),
        ], cwd=runner, check=True)
        output = json.loads(report.read_text())
        missing = [pattern for pattern in BOGO_CASES
                   if not any(fnmatch.fnmatchcase(name, pattern) for name in output["tests"])]
        if missing:
            raise RuntimeError(f"BoGo did not run requested patterns: {missing}")
        results = output["num_failures_by_type"]
        if not results.get("PASS") or any(count for status, count in results.items() if status != "PASS"):
            raise RuntimeError(f"BoGo results: {results}")
        print(f"BoGo passed {results['PASS']} cases", flush=True)


def run_tlsfuzzer(build, checkout):
    # The upstream resumption conversations advertise only RSA-PSS signatures.
    with tempfile.TemporaryDirectory() as directory:
        certs = Path(directory)
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=localhost", "-out", certs / "localhost.pem",
                        "-keyout", certs / "localhost-key.pem"], check=True, stderr=subprocess.DEVNULL)
        with subprocess.Popen([build / "pace_interop_server", certs], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as server:
            try:
                port = str(json.loads(server.stdout.readline())["native_https"])
                for suite in ("TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256"):
                    for script, flag, case in (
                        ("test-tls13-conversation.py", "-C", "sanity"),
                        ("test-tls13-session-resumption.py", "--tls1.3-cipher", "session resumption - PSK_WITH_DHE"),
                    ):
                        subprocess.run([sys.executable, checkout / "scripts" / script, "-h", "127.0.0.1",
                                        "-p", port, flag, suite, case], check=True, timeout=30)
            finally:
                server.stdin.close()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="directory containing the compiled PACE binaries")
    parser.add_argument("--bogo", type=Path,
                        help="BoringSSL ssl/test/runner directory with tests/interop/bogo-http1-alpn.patch applied")
    parser.add_argument("--tlsfuzzer", type=Path, help="tlsfuzzer checkout; use Python with its requirements installed")
    args = parser.parse_args()
    if not (args.bogo or args.tlsfuzzer):
        parser.error("choose at least one peer")
    if args.bogo:
        run_bogo(args.build.resolve(), args.bogo.resolve())
    if args.tlsfuzzer:
        run_tlsfuzzer(args.build.resolve(), args.tlsfuzzer.resolve())
