#!/usr/bin/env python3
"""Profile the 0.6.1 and 1.0.0-rc.1 gateway frontends (symbolized builds) with the gateway runner and the
December gateway-cpu perf hook: one perf record trial and three perf stat trials per variant, alternating."""
import importlib.util, json, sys
from pathlib import Path
from types import SimpleNamespace
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
spec = importlib.util.spec_from_file_location("gateway_profile", R / "benchmarks/results/gateway-cpu-2026-12/profile.py")
gp = importlib.util.module_from_spec(spec); spec.loader.exec_module(gp)
from run_gateway_benchmarks import run_trial  # put on sys.path by profile.py
B = "build/baseline/linux/x86_64/release"; D = "build/dbg/linux/x86_64/releasedbg"
output = Path(sys.argv[1]); output.mkdir(parents=True)
args = SimpleNamespace(pace=str(Path.home() / "pace-bench/pace-1.0.0-rc.1-dbg" / D / "pace_http_gateway"),
                       baseline=str(Path.home() / "pace-bench/pace-0.6.1-dbg" / D / "pace_http_gateway"),
                       baseline_backend="epoll", origin=str(R / B / "pace_http_gateway"), load=str(R / B / "pace_http_load"),
                       nginx=None, bytes=4096, connections=32, iterations=15000, warmup=200, timeout=120)
variants = [("v0.6.1", "baseline"), ("1.0.0-rc.1", "epoll")]
with (output / "trials.jsonl").open("w") as trials:
    for scenario in sys.argv[2].split(","):
        for trial, mode in enumerate(["record", "stat", "stat", "stat"]):
            for name, backend in (variants if trial % 2 == 0 else variants[::-1]):
                destination = output / f"{scenario}-{name}-1-{mode}-{trial}"
                row = run_trial(args, backend, scenario, 1, profile=lambda pid: gp.perf(pid, destination, mode))
                row.update(variant=name, diagnostic=mode, trial=trial, profile=destination.name)
                trials.write(json.dumps(row) + "\n"); trials.flush()
                print(scenario, name, mode, trial, round(row["requests_per_second"]),
                      round(row["server_cpu_seconds"] / row["completed_requests"] * 1e6, 2), flush=True)
