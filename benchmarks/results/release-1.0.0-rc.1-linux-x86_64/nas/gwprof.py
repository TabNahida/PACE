#!/usr/bin/env python3
"""gwprof.py OUTPUT SCENARIO ROUNDS NAME=FRONTEND...: profile one-worker gateway frontends during the timed window.
Each round runs every frontend once under perf record (cycles, no call graph) and once under perf stat."""
import contextlib, json, signal, subprocess, sys, time
from pathlib import Path
from types import SimpleNamespace
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
sys.path.insert(0, str(R / "scripts"))
from run_gateway_benchmarks import run_trial
B = "build/baseline/linux/x86_64/release"
output = Path(sys.argv[1]); scenario = sys.argv[2]; rounds = int(sys.argv[3])
variants = [arg.split("=", 1) for arg in sys.argv[4:]]
output.mkdir(parents=True, exist_ok=True)

@contextlib.contextmanager
def perf(pid, path, mode):
    command = (["record", "-q", "-e", "cycles", "-F", "1999", "-o", str(path) + ".data"] if mode == "record" else
               ["stat", "-x,", "-e", "task-clock,cycles,instructions", "-o", str(path) + ".csv"])
    process = subprocess.Popen(["perf", *command, "-p", str(pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(.2)
    try:
        yield
    finally:
        process.send_signal(signal.SIGINT); process.wait(timeout=10)
    if mode == "record":
        with open(str(path) + ".txt", "w") as report:
            subprocess.run(["perf", "report", "-q", "--stdio", "--no-children", "--sort", "sym", "--percent-limit", "0.2",
                            "-i", str(path) + ".data"], stdout=report, stderr=subprocess.DEVNULL)

with (output / "trials.jsonl").open("a") as trials:
    for trial in range(rounds):
        for mode in ("record", "stat"):
            for name, binary in (variants if trial % 2 == 0 else variants[::-1]):
                args = SimpleNamespace(pace=binary, baseline=binary, baseline_backend="epoll",
                                       origin=str(R / B / "pace_http_gateway"), load=str(R / B / "pace_http_load"),
                                       nginx=None, bytes=4096, connections=32, iterations=15000, warmup=200, timeout=120)
                destination = output / f"{scenario}-{name}-{mode}-{trial}"
                legacy = "0.6.1" in name
                row = run_trial(args, "baseline" if legacy else "epoll", scenario, 1,
                                profile=lambda pid: perf(pid, destination, mode))
                row.update(variant=name, diagnostic=mode, trial=trial)
                trials.write(json.dumps(row) + "\n"); trials.flush()
                print(scenario, name, mode, trial, round(row["requests_per_second"]),
                      round(row["server_cpu_seconds"] / row["completed_requests"] * 1e6, 2), flush=True)
