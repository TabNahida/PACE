#!/usr/bin/env python3
"""Profile the serving process during the gateway runner's timed barrier on Linux."""

import argparse
from contextlib import contextmanager
import gzip
import json
from pathlib import Path
import shlex
import signal
import shutil
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "scripts"))
from run_gateway_benchmarks import add_affinity_arguments, cpu_affinity, digest, run_trial


CALLS = ("accept", "accept4", "connect", "recv", "send", "sendmsg", "epoll_ctl", "epoll_wait")
COUNTERS = struct.Struct(f"={len(CALLS)}Q")


def count_calls(args, workers, binary, library):
    with tempfile.TemporaryDirectory(dir=args.output) as temporary:
        directory = Path(temporary).resolve()
        counters = directory / "counters"
        counters.write_bytes(bytes(COUNTERS.size))
        launcher = directory / "frontend"
        command = ["env", f"LD_PRELOAD={library}", f"PACE_GATEWAY_COUNTERS={counters}", binary]
        launcher.write_text(f'#!/bin/sh\nexec {shlex.join(command)} "$@"\n')
        launcher.chmod(0o700)
        args.pace = str(launcher)

        @contextmanager
        def snapshot(_pid):
            before = COUNTERS.unpack(counters.read_bytes())
            yield
            after = COUNTERS.unpack(counters.read_bytes())
            calls.update((name, end - start) for name, start, end in zip(CALLS, before, after))

        calls = {}
        row = run_trial(args, args.backend, "proxy", workers, profile=snapshot)
        return {**row, "libc_calls": calls}


@contextmanager
def perf(pid, path, mode):
    if mode == "record":
        command = ["record", "-e", "cycles", "-F", "997", "-g", "--call-graph", "dwarf,8192",
                   "-o", path.with_suffix(".data")]
    else:
        command = ["stat", "--no-big-num", "-x,", "-e",
                   "task-clock,cycles,instructions,context-switches,cpu-migrations,cache-misses,page-faults",
                   "-o", path.with_suffix(".csv")]
    with path.with_suffix(".log").open("w") as log:
        process = subprocess.Popen(["perf", *command, "-p", str(pid)], stdout=log, stderr=log)
        try:
            # Frontend workers are already running, with the warmed client held at the barrier.
            time.sleep(.2)
            if process.poll() is not None:
                raise RuntimeError(f"perf failed before the trial: {path.with_suffix('.log')}")
            yield
        finally:
            if process.poll() is None:
                process.send_signal(signal.SIGINT)
            status = process.wait(timeout=10)
        if status not in (0, -signal.SIGINT, 128 + signal.SIGINT):
            raise RuntimeError(f"perf exited {status}: {path.with_suffix('.log')}")
    if mode == "record":
        data = path.with_suffix(".data")
        with path.with_suffix(".self").open("w") as report:
            subprocess.run(["perf", "report", "-i", data, "--stdio", "--no-children", "--call-graph", "none",
                            "--percent-limit", "0.15"], stdout=report, check=True)
        with gzip.open(path.with_suffix(".samples.gz"), "wb") as samples:
            with subprocess.Popen(["perf", "script", "--no-inline", "-i", data, "-F", "period,ip,sym,dso"],
                                  stdout=subprocess.PIPE) as source:
                shutil.copyfileobj(source.stdout, samples)
                if source.wait():
                    raise RuntimeError(f"perf script failed: {data}")
        data.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", action="append", nargs=2, metavar=("NAME", "BINARY"), required=True)
    parser.add_argument("--origin", required=True)
    parser.add_argument("--load", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--workers", type=int, nargs="+", default=[1, 4])
    parser.add_argument("--backend", choices=("epoll", "io_uring"), default="epoll")
    parser.add_argument("--iterations", type=int, default=15000)
    parser.add_argument("--stat-repeats", type=int, default=3)
    parser.add_argument("--calls-library", type=Path, help="Run only the separate libc call-count diagnostic")
    add_affinity_arguments(parser)
    args = parser.parse_args()
    try:
        cpu_affinity(args, max(args.workers), True)
    except ValueError as error:
        parser.error(str(error))
    args.origin = str(Path(args.origin).resolve(strict=True))
    args.load = str(Path(args.load).resolve(strict=True))
    library = args.calls_library.resolve(strict=True) if args.calls_library else None
    args.output.mkdir(parents=True, exist_ok=False)
    args.bytes, args.connections, args.warmup, args.timeout = 4096, 32, 200, 120
    args.variant = [(name, str(Path(path).resolve(strict=True))) for name, path in args.variant]
    (args.output / "manifest.json").write_text(json.dumps({
        "binaries": {name: {"path": path, "sha256": digest(path)}
                     for name, path in [*args.variant, ("origin", args.origin), ("load", args.load)]},
        "perf": subprocess.check_output(["perf", "--version"], text=True).strip(),
        "compiler": subprocess.check_output(["c++", "--version"], text=True).splitlines()[0],
        "runner_sha256": digest(Path(__file__).resolve().parents[3] / "scripts" / "run_gateway_benchmarks.py"),
        "workload": {key: value for key, value in vars(args).items()
                     if key not in {"variant", "origin", "load", "output", "calls_library"}},
        "calls_library_sha256": digest(library) if library else None,
    }, indent=2) + "\n")
    with (args.output / "trials.jsonl").open("w") as output:
        for workers in args.workers:
            modes = ["calls"] if library else ["record"] + ["stat"] * args.stat_repeats
            for trial, mode in enumerate(modes):
                order = args.variant[trial % len(args.variant):] + args.variant[:trial % len(args.variant)]
                for name, path in order:
                    args.pace = path
                    destination = args.output / f"{name}-{workers}-{mode}-{trial}"
                    if library:
                        row = count_calls(args, workers, path, library)
                    else:
                        row = run_trial(args, args.backend, "proxy", workers,
                                        profile=lambda pid: perf(pid, destination, mode))
                    row.update(variant=name, diagnostic=mode, trial=trial, profile=destination.name)
                    output.write(json.dumps(row) + "\n")
                    output.flush()
                    print(name, workers, mode, trial, round(row["requests_per_second"]), flush=True)


if __name__ == "__main__":
    main()
