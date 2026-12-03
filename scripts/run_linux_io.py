#!/usr/bin/env python3
"""Rotate I/O benchmark variants on an idle Linux host.

Each --variant supplies NAME SOURCE BUILD BACKEND URING_MODE QUIC_UDP ZEROCOPY. SOURCE and BUILD
are relative to the launch directory (BUILD is relative to SOURCE). Use the exclusive
benchmark lock. Each completed variant/trial writes its own baseline-runner raw data.
"""

import argparse
import json
import os
import statistics
import tempfile
import time
from collections import defaultdict
from pathlib import Path
from types import SimpleNamespace

from run_baseline import Baseline, git, host, redact_paths, sha256
from run_gateway_benchmarks import host_snapshot, run_trial


DEFAULT_SUITES = ("tcp_echo", "net_hotpaths", "http_close", "websocket", "protocol_multiplex", "quic_transport",
                  "http_gateway", "scaling", "udp_throughput", "relay_throughput")
RATE_METRICS = ("requests_per_second", "p50_us", "p99_us")


class LinuxIO(Baseline):
    def quic_environment(self):
        return {key: os.environ[key] for key in ("PACE_IO_BACKEND", "PACE_QUIC_UDP", "PACE_URING_MODE")}

    def http_gateway(self):
        # One historical proxy workload keeps a paired run short enough to repeat.
        args = SimpleNamespace(pace=str(self.binary("pace_http_gateway")), nginx="/usr/sbin/nginx",
                               load=str(self.binary("pace_http_load")), bytes=4096, connections=32, iterations=5000,
                               warmup=200, timeout=30, origin=self.gateway_origin)
        backend = os.environ["PACE_IO_BACKEND"]
        order = [backend, "nginx"] if self.trial % 2 == 0 else ["nginx", backend]
        rows = []
        errors = {}
        for name in order:
            try:
                rows.append(run_trial(args, name, "proxy", 1))
            except (TimeoutError, RuntimeError, ValueError) as error:
                errors[name] = str(error)
        for row in rows:
            for metric in RATE_METRICS:
                value = row[metric]
                self.summary_rows.append(("http-gateway", f"proxy / 1 worker / {row['backend']}", metric,
                                          value, value, value, 1))
        path = self.raw / "http-gateway.json"
        path.write_text(json.dumps({"trials": rows, "errors": errors}, indent=2) + "\n")
        if errors:
            raise RuntimeError("; ".join(f"{name}: {error}" for name, error in errors.items()))
        return {"raw": "raw/http-gateway.json", "binary_sha256": sha256(args.pace),
                "load_sha256": sha256(args.load), "nginx_sha256": sha256(args.nginx)}


def idle(limit):
    while True:
        start = host_snapshot()
        time.sleep(2)
        end = host_snapshot()
        idle_fraction = (end["idle_ticks"] - start["idle_ticks"]) / (end["total_ticks"] - start["total_ticks"])
        if end["load_average"][0] <= limit and idle_fraction >= 0.90:
            return end
        print(f'Waiting for idle host (load={end["load_average"][0]:.2f}, {idle_fraction:.1%} idle)', flush=True)
        time.sleep(8)


def summarize(output, data):
    lines = ["# Linux I/O paired trials", "",
             "| Variant | Suite | Workload | Metric | Median | Min | Max | Trials |",
             "|:--|:--|:--|:--|--:|--:|--:|--:|"]
    for (name, suite, work, metric), values in sorted(data.items()):
        lines.append(f"| {name} | {suite} | {work} | {metric} | {statistics.median(values):,.3f} | "
                     f"{min(values):,.3f} | {max(values):,.3f} | {len(values)} |")
    (output / "summary.md").write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", action="append", nargs=7, required=True,
                        metavar=("NAME", "SOURCE", "BUILD", "BACKEND", "URING_MODE", "QUIC_UDP", "ZEROCOPY"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--suites", default=",".join(DEFAULT_SUITES))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--gateway-origin", type=Path, help="Use the same PACE origin binary for each proxy trial")
    parser.add_argument("--load-limit", type=float, default=3.0)
    parser.add_argument("--label", default="idle Linux performance host")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    suites = args.suites.split(",")
    variants = args.variant
    origin = str(args.gateway_origin.resolve(strict=True)) if args.gateway_origin else None
    manifest = {"host": host(), "variants": variants, "suites": suites, "load_limit": args.load_limit,
                "repeats": args.repeats, "sources": {},
                "gateway_origin": {"binary": origin, "sha256": sha256(origin)} if origin else None}
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    dataset = defaultdict(list)
    failed = False
    with tempfile.TemporaryDirectory(prefix="gateway-", dir=output) as temporary:
        os.environ["TMPDIR"] = temporary
        tempfile.tempdir = temporary
        for trial in range(args.repeats):
            offset = trial % len(variants)
            for name, source, build, backend, uring_mode, udp, zero_copy in variants[offset:] + variants[:offset]:
                source = Path(source)
                manifest["sources"][name] = git(source, "rev-parse", "HEAD")
                os.environ.update(PACE_IO_BACKEND=backend, PACE_URING_MODE=uring_mode,
                                  PACE_QUIC_UDP=udp, PACE_TCP_ZEROCOPY=zero_copy)
                destination = output / name / f"trial-{trial + 1:02d}"
                measure = LinuxIO(SimpleNamespace(source=source, build_dir=source / build, output=destination,
                                                  repeats=1, label=args.label, quick=False))
                measure.trial = trial
                measure.gateway_origin = origin
                print(f"Trial {trial + 1}/{args.repeats} {name}", flush=True)
                load = idle(args.load_limit)
                failed |= bool(measure.measure(suites))
                (destination / "load.json").write_text(json.dumps({"before": load, "after": host_snapshot()}) + "\n")
                for suite, work, metric, median, _, _, _ in measure.summary_rows:
                    dataset[name, suite, work, metric].append(median)
                add_runner_rows(dataset, name, destination)
                summarize(output, dataset)
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    redact_paths(output, Path.cwd())
    return int(failed)


def add_runner_rows(dataset, name, destination):
    echo = destination / "tcp-echo" / "summary.json"
    if echo.exists():
        for row in json.loads(echo.read_text()):
            for metric in RATE_METRICS:
                dataset[name, "tcp-echo", row["backend"], metric].append(row["median_" + metric])
    scaling = destination / "scaling.json"
    if scaling.exists():
        for row in json.loads(scaling.read_text())["summary"]:
            for metric in RATE_METRICS:
                dataset[name, "scaling", f'{row["mode"]} / {row["workers"]} workers', metric].append(
                    row[metric]["median"])


if __name__ == "__main__":
    raise SystemExit(main())
