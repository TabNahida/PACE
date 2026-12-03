#!/usr/bin/env python3
"""Record alternating parent/candidate CPU probes and their executable hashes."""

import argparse
import csv
from datetime import datetime, timezone
import io
import json
from pathlib import Path
import statistics
import subprocess
import time

from run_baseline import host, sha256


def run(binary, *arguments):
    trial = subprocess.run([binary, *arguments], capture_output=True, text=True, timeout=180)
    if trial.returncode:
        raise SystemExit(f"{binary} exited with {trial.returncode}\n{trial.stdout}{trial.stderr}")
    return trial.stdout


def collect(args):
    executables = {
        "parent": args.parent / "pace_cpu_hotpaths",
        "candidate": args.candidate / "pace_cpu_hotpaths",
    }
    tls = {}
    if args.certs:
        tls = {side: binary.with_name("pace_tls_bench") for side, binary in executables.items()}
        if args.libssl:
            tls["libssl"] = args.libssl

    args.output.mkdir(parents=True, exist_ok=False)
    metrics = {}
    hashes = {
        "micro": {name: sha256(binary) for name, binary in executables.items()},
        "tls": {name: sha256(binary) for name, binary in tls.items()},
    }
    for trial in range(1, args.repeats + 1):
        for kind, binaries, arguments in (("micro", executables, (args.suite,)), ("tls", tls, (args.certs,))):
            order = list(binaries)
            if trial % 2 == 0:
                order.reverse()
            for side in order:
                raw = run(binaries[side], *arguments)
                (args.output / f"{kind}-{side}-{trial}.csv").write_text(raw)
                for row in csv.reader(io.StringIO(raw)):
                    if row[0] in ("operation", "certificate"):
                        continue
                    workload = tuple(row[:2] if kind == "micro" else row[:4])
                    metric = float(row[3 if kind == "micro" else 4])
                    metrics.setdefault(workload, {}).setdefault(side, []).append(metric)
                if kind == "tls" and args.tls_delay:
                    time.sleep(args.tls_delay)
    (args.output / "manifest.json").write_text(json.dumps({
        "measured_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "parent_revision": args.revision,
        "provider": args.provider,
        "host": host(),
        "suite": args.suite,
        "repeats": args.repeats,
        "execution_order": "parent, candidate, libssl if provided; reverse on even trials",
        "seconds_between_tls_probes": args.tls_delay,
        "executable_sha256": hashes,
    }, indent=2) + "\n")

    with (args.output / "summary.csv").open("w", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(["workload", "variant", "median", "min", "max", "samples"])
        for workload, variants in metrics.items():
            for side, rates in variants.items():
                writer.writerow([" / ".join(workload), side, statistics.median(rates), min(rates), max(rates), len(rates)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--parent", type=Path, required=True, help="directory with parent binaries")
    parser.add_argument("--candidate", type=Path, required=True, help="directory with candidate binaries")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--revision", required=True, help="parent source revision")
    parser.add_argument("--provider", required=True, choices=("openssl", "aws-lc"))
    parser.add_argument("--suite", default="all", choices=("all", "runtime", "http1", "huffman", "crypto"))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--certs", type=Path, help="loopback fixture directory for the optional TLS probe")
    parser.add_argument("--libssl", type=Path, help="optional 86b4a7a TLS probe")
    parser.add_argument("--tls-delay", type=float, default=0, help="seconds between loopback TLS probes")
    args = parser.parse_args()
    if not 1 <= args.repeats <= 50:
        parser.error("--repeats must be in 1..50")
    if args.libssl and not args.certs:
        parser.error("--libssl requires --certs")
    if args.tls_delay < 0:
        parser.error("--tls-delay must be nonnegative")
    collect(args)


if __name__ == "__main__":
    main()
