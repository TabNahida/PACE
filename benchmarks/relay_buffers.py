"""Run from the repository root. Print measurements only after clean exits."""
import argparse
import csv
import os
from pathlib import Path
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("binary", type=Path)
parser.add_argument("--rounds", type=int, default=5)
parser.add_argument("--total-mib", type=int, default=128)
parser.add_argument("--transport", choices=("tcp", "tls", "quic"))
parser.add_argument("--streams", type=int, choices=(1, 8))
args = parser.parse_args()
if args.rounds < 1 or args.total_mib < 8 or args.total_mib % 8:
    parser.error("choose a positive round count and a total divisible by 8")
out = csv.writer(sys.stdout, lineterminator="\n")
out.writerow(["round", "backend", "transport", "policy", "streams", "mib_per_stream", "mib_s",
              "writes_per_mib", "cpu_percent", "cpu_ms_per_mib", "peak_active_buffer_bytes"])
policies = ["fixed", "grow", "frame"]
transports = (args.transport,) if args.transport else ("tcp", "tls", "quic")
counts = (args.streams,) if args.streams else (1, 8)
for transport in transports:
    for streams in counts:
        for iteration in range(args.rounds + 1):
            total = args.total_mib if iteration else 8
            for i in range(3):
                policy = policies[(iteration + i) % 3]
                result = subprocess.check_output([args.binary.resolve(), transport, policy, str(streams),
                                                  str(total // streams)], timeout=120, text=True)
                row = result.strip().split(",")
                if len(row) != 10 or row[0] != os.getenv("PACE_IO_BACKEND", row[0]):
                    raise RuntimeError(f"unexpected probe output {result}")
                if iteration:
                    out.writerow([iteration, *row])
                    sys.stdout.flush()
