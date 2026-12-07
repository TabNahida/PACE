#!/usr/bin/env python3
"""Attribute TLS server CPU time per handshake, by sampling each server of one TLS case with perf.

Run from the synced repository root inside nas.sh bench, after the pace, pace-aws and rust build stages:
    python3 benchmarks/results/external-peers-2026-12/raw/tls-profile/profile.py build/results/tls-profile
Each server runs under `perf record -e cpu-clock` for one trial of the suite's client. The script writes perf's
symbol table for each server and summary.csv, the sampled CPU time per connection in each category.
"""
import argparse
import collections
import csv
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "external-2026-12"))
import run  # noqa: E402

PEERS = {"pace": run.PEER, "pace-aws": run.PEER_AWS, "rustls": run.RUST}
# The first matching row names the category. Symbols of the server binary that match none are library glue:
# EVP and provider dispatch, HMAC and HKDF wrappers, ASN.1 and the library's own memory functions.
CATEGORIES = (
    ("X25519", r"x25519|curve25519|^fe_|^cmov$|^ge_"),
    ("P-256 ECDSA and bignum", r"nistz256|p256|^bn_|^BN_|bignum|ecdsa|^ec_|^EC_|ossl_ec"),
    ("SHA-2 and SHA-3 blocks", r"sha256|sha512|keccak"),
    ("Random numbers", r"jent|rdrand|drbg|rand_|RAND_|xoshiro"),
    ("AES-GCM", r"aes|gcm|ghash"),
    ("Protocol code", r"pace::|rustls|tokio|core::|alloc::|std::|mio::|webpki|^<"),
)


def category(dso, symbol):
    if "kernel" in dso:
        return "Kernel"
    if not dso.startswith(("pace_external_peer", "comparison-server")):
        return "libc and libstdc++"
    return next((name for name, pattern in CATEGORIES if re.search(pattern, symbol)), "Crypto library glue")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("output", type=Path)
    parser.add_argument("--case", default="13-X25519-ecdsa-full")
    parser.add_argument("--handshakes", type=int, default=3000)
    parser.add_argument("--port", type=int, default=38443)
    args = parser.parse_args()
    case = next(c for c in run.cases_for("tls") if "-".join(c) == args.case)
    version, group, cert_type, mode = case
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    rows = []
    with tempfile.TemporaryDirectory(prefix="run-", dir=args.output.parent) as tmp:
        scratch = Path(tmp)
        cert, key = run.make_fixtures(scratch, {})[cert_type]
        for peer, binary in PEERS.items():
            data = scratch / f"{peer}.perf"
            server = ["perf", "record", "--no-buildid-cache", "-e", "cpu-clock", "-F", "4999", "-o", str(data), "--",
                      *run.pinned("4", binary, "tls", args.port, 1, cert, key, version, group, mode)]
            load = run.pinned("8", run.TLS_CLIENT, args.port, cert, version, group, mode, cert_type, args.handshakes)
            with run.server(server, args.output / f"{peer}.server", args.port):
                samples = list(map(int, run.checked(load).stdout.splitlines()[1:]))
            if len(samples) != args.handshakes:
                raise ValueError("incomplete TLS measurements")
            report = run.checked(["perf", "report", "-i", str(data), "--stdio", "--sort", "dso,symbol"]).stdout
            report = "\n".join(line.rstrip() for line in report.splitlines() if line.strip()) + "\n"
            # Long C++ and Rust symbols are cut in the saved table. The categories below use the whole name.
            saved = "".join(line[:160] + "\n" for line in report.replace(str(run.ROOT), "$ROOT").splitlines())
            (args.output / f"{peer}.symbols.txt").write_text(saved)
            # One untimed connection precedes the measured ones.
            total_us = int(re.search(r"Event count \(approx\.\): (\d+)", report)[1]) / 1000 / (args.handshakes + 1)
            shares = collections.Counter()
            for line in report.splitlines():
                if match := re.match(r"\s+([\d.]+)%\s+(\S+)\s+\[.\]\s+(.*)", line):
                    shares[category(match[2], match[3])] += float(match[1])
            rows.append((peer, "Total", total_us))
            rows.extend((peer, name, total_us * share / 100) for name, share in shares.most_common())
            print(json.dumps({"peer": peer, "handshakes_per_s": len(samples) * 1e9 / sum(samples),
                              "server_cpu_us": round(total_us, 1)}), flush=True)
    with (args.output / "summary.csv").open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(("case", "peer", "category", "server_cpu_us_per_connection"))
        writer.writerows((args.case, peer, name, f"{value:.1f}") for peer, name, value in rows)


if __name__ == "__main__":
    raise SystemExit(main())
