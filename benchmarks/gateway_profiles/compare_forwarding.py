#!/usr/bin/env python3
"""Check and render the archived PACE 1.3.0 forwarding trials."""
import argparse
import gzip
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from report_paced_matrix import require, stats, validate_trial
sys.path.pop(0)


def sequence(repeats, focused=False):
    for size in (65536, 4096):
        for workers, connections in ((1, 32), (4, 32), (4, 256)):
            if focused and (size, workers, connections) != (65536, 4, 32):
                continue
            for backend in ("paced-epoll", "paced-io_uring"):
                for i in range(repeats):
                    for variant in (("after", "before") if i % 2 else ("before", "after")):
                        yield size, workers, connections, backend, i + 1, variant


def check(row, job, seconds):
    size, workers, connections, backend, index, variant = job
    require(row["variant"] == variant, "out-of-order build")
    validate_trial(row, "proxy_site", backend, workers, index, size, connections, 0, seconds)


def render(data, preview=False, focused=False):
    seconds, repeats = (3, 2) if preview else (30, 6)
    jobs = list(sequence(repeats, focused))
    plan = data["plan"]
    require(plan.get("focused", False) is focused, "wrong workload selection")
    require(plan["platform"].startswith("Linux-") and (plan["seconds"], plan["repeats"]) == (seconds, repeats),
            "wrong measurement settings")
    require(all(re.fullmatch("[a-f0-9]{64}", plan["sha256"][name])
                for name in ("before", "after", "pace", "load", "runner", "comparison")), "incomplete build hashes")
    require(plan["sha256"]["before"] != plan["sha256"]["after"], "identical front ends")
    require(len(data["trials"]) == len(jobs), "incomplete paired trials")
    groups = {}
    for job, row in zip(jobs, data["trials"]):
        check(row, job, seconds)
        groups.setdefault(job[:4], {"before": [], "after": []})[job[-1]].append(row)
    total = sum(row["completed_requests"] for row in data["trials"])
    lines = ["# Reading fixed-length HTTP/1 responses", "",
             f"{len(jobs)} trials verified {total:,} responses. Each build ran {repeats} times for {seconds} s "
             "in alternating order, using the same origins, clients, CPU assignments and Host route. "
             "Values show medians before and after the change. The last column counts pairs where the "
             "new build completed more requests per second. See [methodology](README.md).", "",
             "| Body B | Workers | Connections | Backend | Req/s | Δ req/s | p99 µs | CPU µs/req | RSS MiB | Faster |",
             "|--:|--:|--:|:--|--:|--:|--:|--:|--:|--:|"]
    for (size, workers, connections, backend), rows in groups.items():
        a, b = stats(rows["before"]), stats(rows["after"])
        wins = sum(y["requests_per_second"] > x["requests_per_second"]
                   for x, y in zip(rows["before"], rows["after"]))
        lines.append(f"| {size:,} | {workers} | {connections} | {backend.removeprefix('paced-')} | "
                     f"{a['rps']:,.0f} → {b['rps']:,.0f} | {100*(b['rps']/a['rps']-1):+.2f}% | "
                     f"{a['p99']:g} → {b['p99']:g} | {a['cpu']:.2f} → {b['cpu']:.2f} | "
                     f"{a['rss']:.2f} → {b['rss']:.2f} | {wins}/{repeats} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--preview", action="store_true", help="Read a short preview archive")
    parser.add_argument("--focused", action="store_true", help="Only 64 KiB, four workers and 32 connections")
    parser.add_argument("--check", action="store_true", help="Check existing records and table without launching processes")
    args = parser.parse_args()
    archive = args.output / "forwarding.json.gz"
    report = args.output / "forwarding.md"
    result = render(json.loads(gzip.decompress(archive.read_bytes())), args.preview, args.focused)
    if args.check:
        require(result == report.read_text(encoding="utf-8"), "outdated forwarding comparison")
    else:
        report.write_text(result, encoding="utf-8")


if __name__ == "__main__":
    main()
