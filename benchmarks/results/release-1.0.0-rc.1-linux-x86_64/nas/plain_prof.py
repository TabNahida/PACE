#!/usr/bin/env python3
"""plain_prof.py (plain_h1.py under perf record) OUTPUT ROUNDS NAME=GATEWAY...: the plain HTTP/1 "origin" handler of pace_http_gateway (4 KiB GET, one
worker) under the gateway load generator; CPU per validated request, rotating the binaries each round."""
import contextlib, json, os, signal, subprocess, sys, time
from pathlib import Path
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
sys.path.insert(0, str(R / "scripts"))
import run_gateway_benchmarks as g
B = "build/baseline/linux/x86_64/release"
@contextlib.contextmanager
def perf(pid, path):
    process = subprocess.Popen(["perf", "record", "-q", "-e", "cycles", "-F", "1999", "-o", str(path) + ".data", "-p",
                                str(pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(.2)
    try:
        yield
    finally:
        process.send_signal(signal.SIGINT); process.wait(timeout=10)
    with open(str(path) + ".txt", "w") as report:
        subprocess.run(["perf", "report", "-q", "--stdio", "--no-children", "--sort", "dso,sym", "--percent-limit", "0",
                        "-i", str(path) + ".data"], stdout=report, stderr=subprocess.DEVNULL)

output = Path(sys.argv[1]); rounds = int(sys.argv[2]); variants = [a.split("=", 1) for a in sys.argv[3:]]
with output.open("w") as out:
    for trial in range(rounds):
        order = variants[trial % len(variants):] + variants[:trial % len(variants)]
        for name, binary in order:
            listen = g.port()
            env = g.process_environment({**g.PACE_TRANSPORT, "PACE_IO_BACKEND": "epoll"})
            p = subprocess.Popen([binary, "origin", str(listen), "1", "-", "0", "4096"], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL, env=env, start_new_session=True)
            try:
                g.wait_listening(p, listen)
                load = subprocess.Popen([str(R / B / "pace_http_load"), str(listen), "32", "5000", "200", "4096",
                                         "--measurement-barriers"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
                record, before, after, _, _ = g.measure_load(load, p.pid, 120, lambda pid: perf(pid, output.parent / f"{output.stem}-{name}-{trial}"))
                delta = g.resource_delta(before, after, p.pid, 1)
                row = {"variant": name, "trial": trial, "requests_per_second": record["requests_per_second"],
                       "completed_requests": record["completed_requests"], "validated": record["validated"],
                       "server_cpu_seconds": delta["server_cpu_seconds"]}
                out.write(json.dumps(row) + "\n"); out.flush()
                print(name, trial, round(row["requests_per_second"]),
                      round(row["server_cpu_seconds"] / row["completed_requests"] * 1e6, 2), flush=True)
            finally:
                os.killpg(p.pid, signal.SIGTERM); p.wait()
