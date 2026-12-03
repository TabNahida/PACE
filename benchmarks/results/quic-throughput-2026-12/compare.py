"""Alternate QUIC binaries under the same workload and preserve each trial."""

import argparse
import json
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--workload", choices=("bulk", "latency"))
    parser.add_argument("variant", nargs="+", help="label,source,binary[,udp mode]")
    args = parser.parse_args()

    variants = [variant.split(",") for variant in args.variant]
    for trial in range(1, args.repeats + 1):
        order = variants if trial % 2 else reversed(variants)
        for label, source, binary, *mode in order:
            env = dict(os.environ, PACE_QUIC_UDP=mode[0] if mode else "single")
            workloads = (args.workload,) if args.workload else ("bulk", "latency")
            for workload in workloads:
                values = subprocess.check_output(
                    [Path(binary).resolve(), workload], cwd=source, env=env, text=True, timeout=60
                ).strip().split(",")
                if workload == "bulk":
                    record = {"goodput_mib_s": float(values[0])}
                else:
                    record = {"rtt_p50_us": float(values[0]), "rtt_p99_us": float(values[1])}
                record["peak_rss_kib"] = int(values[-1])
                print(json.dumps(dict(trial=trial, variant=label, workload=workload, **record)), flush=True)


if __name__ == "__main__":
    main()
