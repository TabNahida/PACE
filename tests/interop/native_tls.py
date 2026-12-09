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


# Negative and edge-case families. Each runs every TLS (not DTLS or QUIC) case the pinned runner generates for it.
# bogo_config.json disables the cases PACE fails by design, each with its reason. A case that needs a shim flag
# PACE does not implement (renegotiation, TLS 1.0 and 1.1, peer signature and curve reporting, OCSP and SCT
# callbacks, Channel ID, NPN...) reports SKIP; every case that runs must pass.
BOGO_FAMILIES = (
    "Downgrade-*", "VersionNegotiation-*", "MinimumVersion-*", "WrongMessageType-*", "TrailingMessageData-*",
    "Unexpected*", "EarlyData-UnexpectedHandshake-*", "ClientAuth-*", "*SkipCertificateVerify*",
    "NoClientCertificate-*", "Renegotiate-*", "*HelloRequest*", "OCSPStapling-*", "TLS-ECH-Server-*",
    "TLS-ECH-Client-*", "Resume-*", "*EarlyData*", "*-InvalidSignature-*", "*-VerifyDefault-*", "*-SignDefault-*",
    "Garbage*", "BadECDSA-*", "Duplicate*", "ExtensionTrailingData-*", "TrailingDataWithFinished-*",
    "CorruptTicket-*", "KeyUpdate-*", "*HelloRetryRequest*", "ServerNameExtension*", "*ChangeCipherSpec*",
    "Basic-*", "TLS13-*", "CurveTest-*", "ALPN*",
)


def run_bogo(build, runner):
    with tempfile.TemporaryDirectory() as temp:
        report = Path(temp) / "bogo.json"
        # PACE's error strings are not BoringSSL's, so the runner checks outcomes and the alerts it receives,
        # not the shim's error text (-loose-errors).
        subprocess.run([
            "go", "test", ".", "-count=1", "-args", "-shim-path", str(build / "pace_bogo_shim"),
            "-shim-config", str(ROOT / "tests/interop/bogo_config.json"),
            "-test", ";".join(BOGO_CASES + BOGO_FAMILIES), "-skip", "*ImplicitHandshake;*DTLS*;*QUIC*",
            "-loose-errors", "-json-output", str(report),
        ], cwd=runner, check=False)
        output = json.loads(report.read_text())
        tests = output["tests"]
        missing = [pattern for pattern in BOGO_CASES + BOGO_FAMILIES
                   if not any(fnmatch.fnmatchcase(name, pattern) for name in tests)]
        if missing:
            raise RuntimeError(f"BoGo did not run requested patterns: {missing}")
        failed = sorted(name for name, result in tests.items() if result["actual"] not in ("PASS", "SKIP"))
        if failed:
            raise RuntimeError(f"BoGo failures: {failed}")
        # The positive cases need no unimplemented flag: each must run and pass.
        skipped = sorted(name for name, result in tests.items() if result["actual"] == "SKIP"
                         and any(fnmatch.fnmatchcase(name, pattern) for pattern in BOGO_CASES))
        if skipped:
            raise RuntimeError(f"BoGo skipped required cases: {skipped}")
        results = output["num_failures_by_type"]
        print(f"BoGo passed {results.get('PASS', 0)} cases and skipped {results.get('SKIP', 0)} that need "
              "unimplemented shim flags", flush=True)


# tlsfuzzer scripts that negotiate TLS 1.3 with the PACE HTTPS server: (endpoint, script, arguments, probes left
# out with the reason). tlsfuzzer's TLS 1.2 scripts (test-fuzzed-*, test-invalid-* and the other non-tls13 ones)
# send no extended_master_secret, which PACE requires for TLS 1.2, so they cannot get past the ClientHello; the
# BoGo families cover those checks. Scripts for groups, signatures and suites PACE does not implement (FFDHE,
# secp521r1, X448, brainpool, ML-DSA, CCM, RSA-PSS certificates, external PSKs) are not listed.
# Code points that tlsfuzzer's extension scripts treat as unassigned but PACE interprets, so that an empty or random
# body is malformed: compress_certificate, delegated_credentials, session_ticket, both ALPS code points,
# ech_outer_extensions and encrypted_client_hello.
INTERPRETED = [f"--exc={code}" for code in (27, 34, 35, 0x4469, 0x44CD, 0xFD00, 0xFE0D)]
TLSFUZZER = (
    ("native_https", "test-tls13-conversation.py", [], {}),
    ("native_https", "test-tls13-ccs.py", [], {}),
    ("native_https", "test-tls13-empty-alert.py", [], {}),
    ("native_https", "test-tls13-finished.py", [], {
        f"padding - cipher TLS_AES_{bits}_GCM_SHA{sha}, pad_byte 0, pad_left 0, pad_right {size}":
            "PACE refuses a client Finished over its 128 KiB limit with decode_error when the header arrives and "
            "closes at once (RFC 8446 section 6), while tlsfuzzer is still sending the rest; tlsfuzzer's "
            "broken-pipe handling then skips the expected alert and reads it as unexpected"
        for bits, sha in ((128, 256), (256, 384))
        for size in (0x20000, 0x30000, 2**24 - 1 - sha // 8)
    }),
    ("native_https", "test-tls13-finished-plaintext.py", [], {}),
    ("native_https", "test-tls13-invalid-ciphers.py", [], {}),
    ("native_https", "test-tls13-keyshare-omitted.py", [], {}),
    ("native_https", "test-tls13-keyupdate.py", ["--coalescing"], {
        "app data split, conversation with KeyUpdate msg":
            "PACE answers update_requested before its next application data record, as RFC 8446 section 4.6.3 "
            "requires, and the HTTP server writes nothing until the rest of the request, which the probe holds "
            "back until it sees the answer",
    }),
    ("native_https", "test-tls13-legacy-version.py", [], {}),
    ("native_https", "test-tls13-nociphers.py", [], {}),
    ("native_https", "test-tls13-pkcs-signature.py", [], {}),
    ("native_https", "test-tls13-record-layer-limits.py", [], {}),
    ("native_https", "test-tls13-record-padding.py", [], {}),
    ("native_https", "test-tls13-signature-algorithms.py", [], {}),
    ("native_https", "test-tls13-zero-content-type.py", [], {}),
    ("native_https", "test-tls13-zero-length-data.py", [], {}),
    ("native_https", "test-tls13-hrr.py", ["--cookie"], {}),
    ("native_https", "test-tls13-count-tickets.py", ["-t", "1"], {}),
    ("native_https", "test-tls13-large-number-of-extensions.py", INTERPRETED, {}),
    ("native_https", "test-tls13-0rtt-garbage.py", ["--cookie"], {
        "handshake with invalid 0-RTT and unknown version (downgrade to TLS 1.2)":
            "the TLS 1.2 ClientHello has no extended_master_secret, which PACE requires",
    }),
    ("native_https", "test-tls13-shuffled-extentions.py", ["--cookie", *INTERPRETED], {}),
    ("native_https", "test-tls13-no-unknown-groups.py", ["--cookie", "--groups", "x25519,secp256r1,secp384r1"], {
        "long list of unknown (between 4356 and 4611)": "the range includes X25519MLKEM768 (0x11ec), which PACE supports",
    }),
    ("native_https", "test-tls13-unrecognised-groups.py", ["--cookie"], {
        name.format(kind=kind, size=size): "PACE does not implement FFDHE"
        for name in ("known group ffdhe2048 and unknown groups from {kind} range, key_share of size {size}",
                     "only unknown key_share from {kind} range, key_share of size {size} + ffdhe2048 in supported_groups")
        for kind in ("EC", "FFDHE") for size in (64, 128, 256, 512, 1024, 2048)
    }),
    ("native_https", "test-tls13-unencrypted-alert.py", [], {
        "unencrypted Alert": "PACE answers a plaintext record under handshake keys with unexpected_message (RFC 8446 "
                             "section 5) instead of closing silently",
    }),
    ("native_https", "test-tls13-multiple-ccs-messages.py", [], {
        "CH and multiple CCS Messages in one TCP packet": "PACE drops up to 32 compatibility ChangeCipherSpec records",
        "multiple CCS Messages in one TCP packet": "PACE drops up to 32 compatibility ChangeCipherSpec records",
        "second CCS before client finished": "PACE drops up to 32 compatibility ChangeCipherSpec records",
    }),
    ("native_https", "test-tls13-connection-abort.py", [], {
        "After NewSessionTicket": "PACE sends the HTTP response with the ticket, before the probe closes",
    }),
)


def run_tlsfuzzer(build, checkout):
    with tempfile.TemporaryDirectory() as directory:
        certs = Path(directory)
        # The upstream resumption conversations advertise only RSA-PSS signatures. The client certificate for
        # post-handshake authentication is its own trust anchor (client-ca.pem).
        for name in ("localhost", "client"):
            subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                            "-subj", f"/CN={name}", "-out", certs / f"{name}.pem",
                            "-keyout", certs / f"{name}-key.pem"], check=True, stderr=subprocess.DEVNULL)
        (certs / "client-ca.pem").write_bytes((certs / "client.pem").read_bytes())
        pha = ["-k", str(certs / "client-key.pem"), "-c", str(certs / "client.pem"), "--pha-as-reply"]
        runs = [
            *TLSFUZZER,
            ("native_pha", "test-tls13-post-handshake-auth.py", pha, {}),
            ("native_pha_required", "test-tls13-post-handshake-auth.py", [*pha, "--cert-required"], {}),
        ]
        with subprocess.Popen([build / "pace_interop_server", certs], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as server:
            try:
                ports = json.loads(server.stdout.readline())
                port = str(ports["native_https"])
                for suite in ("TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256"):
                    for script, flag, case in (
                        ("test-tls13-conversation.py", "-C", "sanity"),
                        ("test-tls13-session-resumption.py", "--tls1.3-cipher", "session resumption - PSK_WITH_DHE"),
                    ):
                        subprocess.run([sys.executable, checkout / "scripts" / script, "-h", "127.0.0.1",
                                        "-p", port, flag, suite, case], check=True, timeout=30)
                for endpoint, script, arguments, skipped in runs:
                    excluded = [option for probe in skipped for option in ("-e", probe)]
                    print(f"tlsfuzzer {script} on {endpoint}", flush=True)
                    subprocess.run([sys.executable, checkout / "scripts" / script, "-h", "127.0.0.1",
                                    "-p", str(ports[endpoint]), *arguments, *excluded],
                                   check=True, timeout=600, cwd=checkout)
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
