#!/usr/bin/env python3
r"""Compare PACE resource profiles with one fresh process per measurement.

Example:
  python3 scripts/compare_resource_profiles.py --bin-dir build/new --baseline-dir build/old \
    --probes wakeups udp --rounds 5 --output benchmark-results/profiles.json

Each round rotates the selected profiles and reverses the order of paired builds.
Only complete, validated runs produce medians. There are no performance gates.
"""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
from pathlib import Path
import platform
from statistics import median
import subprocess
import sys


PROFILES = ("throughput", "low-memory", "low-power", "balanced")
DEFAULT_PROBES = ("wakeups", "udp", "h2", "http_idle")
# Each key is a required JSON field. The label and divisor only affect the printed table.
COLUMNS = {
    "wakeups": {
        "wall_ns": ("wall_ms", 1e6), "cpu_ns": ("cpu_ms", 1e6),
        "inbox_wake_requests": ("wake_reqs", 1), "interrupt_wakeups": ("interrupts", 1),
        "latency_p99_ns": ("p99_us", 1e3), "idle_p99_ns": ("idle_p99_us", 1e3),
        "busy_p99_ns": ("busy_p99_us", 1e3),
    },
    "udp": {
        "retained_capacity_bytes": ("retained_KiB", 1024), "peak_rss_bytes": ("peak_MiB", 1024**2),
        "packets_per_second": ("packets/s", 1), "p99_ns": ("p99_us", 1e3),
    },
    "h2": {
        "resident_bytes": ("resident_MiB", 1024**2), "resident_after_bulk_bytes": ("post_bulk_MiB", 1024**2),
        "requests_per_second": ("requests/s", 1),
        "p50_ns": ("p50_us", 1e3), "p99_ns": ("p99_us", 1e3), "bulk_bytes_per_second": ("bulk_MiB/s", 1024**2),
    },
    "frames": {
        "frames_ns": ("frame_ms", 1e6), "cache_retained_bytes": ("retained_KiB", 1024),
        "busy_wake_requests": ("wake_reqs", 1), "late_p99_ns": ("late_p99_us", 1e3),
    },
    "tls": {
        "retained_capacity_bytes": ("record_KiB", 1024), "resident_bytes": ("resident_MiB", 1024**2),
        "requests_per_second": ("echoes/s", 1), "p50_ns": ("p50_us", 1e3), "p99_ns": ("p99_us", 1e3),
    },
    "websocket": {
        "resident_bytes": ("resident_MiB", 1024**2), "resident_after_bulk_bytes": ("post_bulk_MiB", 1024**2),
        "resident_after_small_bytes": ("small_MiB", 1024**2), "retained_capacity_bytes": ("payload_KiB", 1024),
        "send_first_bytes": ("send1_KiB", 1024), "send_small_bytes": ("send4_KiB", 1024),
        "requests_per_second": ("echoes/s", 1), "p50_ns": ("p50_us", 1e3), "p99_ns": ("p99_us", 1e3),
    },
    "dns": {"send_calls": ("send_calls", 1)},
    "http_idle": {
        "idle_blocking_polls": ("idle_polls", 1), "extra_blocking_polls": ("extra_polls", 1),
        "burst_requests_per_second": ("burst_req/s", 1),
    },
}
METRICS = {name: tuple(fields) for name, fields in COLUMNS.items()}
METRICS["wakeups"] += ("callbacks", "voluntary_cs", "involuntary_cs", "latency_p50_ns")
METRICS["websocket"] += ("send_bulk_bytes",)
NULLABLE = {"cpu_ns", "voluntary_cs", "involuntary_cs", "interrupt_wakeups"}
WORKLOAD = {
    "wakeups": ("epochs", "window", "idle_ms", "callbacks"),
    "udp": ("packets", "payload_bytes"),
    "h2": ("connections", "requests", "window"),
    "frames": ("frames_per_batch", "batches", "bursts", "delivered", "interval_ms", "timers"),
    "tls": ("connections", "requests", "payload_bytes"),
    "websocket": ("connections", "requests", "small_bytes", "bulk_bytes", "recovery_frames"),
    "dns": ("queries",),
    "http_idle": ("rounds", "send_timeout_ms", "idle_ms", "burst_requests"),
}


def run_probe(executable, probe, profile):
    process = subprocess.run([str(executable), profile], capture_output=True, text=True, timeout=30,
                             cwd=Path(__file__).resolve().parents[1])
    if process.returncode:
        raise ValueError(f"exit {process.returncode}: {process.stderr.strip() or process.stdout.strip()}")
    if len(process.stdout.splitlines()) != 1:
        raise ValueError("expected exactly one JSON line on stdout")
    record = json.loads(process.stdout)
    if not isinstance(record, dict) or record.get("profile") != profile:
        raise ValueError(f"expected a JSON object for profile {profile}")
    if not isinstance(record.get("backend"), str) or not record["backend"]:
        raise ValueError("missing I/O backend")
    if any(type(record.get(key)) is not int or record[key] <= 0 for key in WORKLOAD[probe]):
        raise ValueError("missing or invalid workload")
    if probe in ("udp", "h2", "tls", "websocket") and record.get("verified") is not True:
        raise ValueError("probe verification did not pass")
    for field in METRICS[probe]:
        if field not in record:
            raise ValueError(f"missing {field}")
        value = record[field]
        if value is None and field in NULLABLE:
            continue
        if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
            raise ValueError(f"invalid {field}: {value!r}")
    if probe == "wakeups" and record["latency_p50_ns"] > record["latency_p99_ns"]:
        raise ValueError("inconsistent forwarding latency percentiles")
    if probe in ("h2", "tls", "websocket") and record["p50_ns"] > record["p99_ns"]:
        raise ValueError("inconsistent request latency percentiles")
    if probe == "http_idle" and record["extra_blocking_polls"] > record["idle_blocking_polls"]:
        raise ValueError("extra polls exceed total blocking polls")
    json.dumps(record, allow_nan=False)
    return record


def summarize(records, probe):
    result = {}
    for field in METRICS[probe]:
        values = [record[field] for record in records]
        result[field] = None if None in values else median(values)
    return result


def print_table(medians):
    for probe, builds in medians.items():
        columns = COLUMNS[probe]
        print(f"\n{probe} medians")
        print(f"{'build':<7} {'profile':<11}", *(f"{label:>13}" for label, _ in columns.values()))
        for build, profiles in builds.items():
            for profile, row in profiles.items():
                values = ["n/a" if row[key] is None else f"{row[key] / scale:,.2f}"
                          for key, (_, scale) in columns.items()]
                print(f"{build:<7} {profile:<11}", *(f"{v:>13}" for v in values))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bin-dir", type=Path, required=True, help="Directory containing pace_profile_* executables")
    parser.add_argument("--baseline-dir", type=Path, help="Optional directory containing the matching before build")
    parser.add_argument("--rounds", type=int, default=5, help="Measurements per build, profile and probe (default 5)")
    parser.add_argument("--probes", nargs="+", default=DEFAULT_PROBES,
                        help="Available: " + ", ".join(METRICS) + ". Default: " + ", ".join(DEFAULT_PROBES))
    parser.add_argument("--profiles", nargs="+", choices=PROFILES, default=PROFILES,
                        help="Profiles supported by both builds (default: all four)")
    parser.add_argument("--output", type=Path, required=True, help="JSON file for raw observations and medians")
    args = parser.parse_args()
    probes = [name.removeprefix("pace_profile_") for group in args.probes for name in group.split(",")]
    if len(set(probes)) != len(probes) or any(p not in METRICS for p in probes):
        parser.error("select distinct probes from " + ", ".join(METRICS))
    if args.rounds < 1 or args.output.suffix.lower() != ".json":
        parser.error("--rounds must be positive and --output must end in .json")

    profiles = args.profiles
    if len(set(profiles)) != len(profiles):
        parser.error("select distinct profiles")
    builds = {"before": args.baseline_dir} if args.baseline_dir else {}
    builds["after"] = args.bin_dir
    binaries = {}
    for build, directory in builds.items():
        binaries[build] = {}
        for probe in probes:
            filename = "pace_resource_profiles" if probe == "frames" else f"pace_profile_{probe}"
            filename += (".exe" if sys.platform == "win32" else "")
            path = (directory / filename).resolve()
            if not path.is_file():
                parser.error(f"missing executable {path}")
            binaries[build][probe] = {"path": str(path), "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}

    report = {
        "started_utc": datetime.now(timezone.utc).isoformat(), "platform": platform.platform(),
        "rounds": args.rounds, "binaries": binaries, "runs": [], "status": "running",
    }
    rows = {p: {b: {profile: [] for profile in profiles} for b in builds} for p in probes}
    workloads = {}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for index in range(args.rounds):
        offset = index % len(profiles)
        order = list(builds) if index % 2 == 0 else list(reversed(builds))
        print(f"Round {index + 1}/{args.rounds}", file=sys.stderr, flush=True)
        for probe in probes:
            for profile in profiles[offset:] + profiles[:offset]:
                for build in order:
                    run = {"round": index + 1, "variant": build, "probe": probe, "profile": profile}
                    try:
                        record = run_probe(binaries[build][probe]["path"], probe, profile)
                        workload = tuple(record[k] for k in ("backend", *WORKLOAD[probe]))
                        if workloads.setdefault(probe, workload) != workload:
                            raise ValueError("backend or workload changed during comparison")
                    except (OSError, ValueError, OverflowError, subprocess.TimeoutExpired) as error:
                        report.update(status="failed", failure={**run, "error": str(error)})
                        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
                        print(f"Probe failed: {report['failure']}", file=sys.stderr)
                        return 1
                    report["runs"].append({**run, "record": record})
                    rows[probe][build][profile].append(record)

    report["medians"] = {
        p: {b: {profile: summarize(records, p) for profile, records in groups.items()}
            for b, groups in variants.items()}
        for p, variants in rows.items()
    }
    report["status"] = "completed"
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print_table(report["medians"])
    print(f"Raw observations: {args.output}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as error:
        sys.exit(str(error))
