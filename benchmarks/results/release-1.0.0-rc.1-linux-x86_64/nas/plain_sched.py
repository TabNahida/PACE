#!/usr/bin/env python3
"""plain_sched.py NAME=GATEWAY...: threads, context switches and migrations of the plain HTTP/1 origin path."""
import contextlib, os, signal, subprocess, sys
from pathlib import Path
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
sys.path.insert(0, str(R / "scripts"))
import run_gateway_benchmarks as g
B = "build/baseline/linux/x86_64/release"
def counters(pid):
    total = {"threads": 0, "voluntary": 0, "involuntary": 0}
    for task in Path(f"/proc/{pid}/task").iterdir():
        total["threads"] += 1
        for line in (task / "status").read_text().splitlines():
            if line.startswith("voluntary_ctxt_switches"): total["voluntary"] += int(line.split()[1])
            if line.startswith("nonvoluntary_ctxt_switches"): total["involuntary"] += int(line.split()[1])
    return total
for name, binary in (a.split("=", 1) for a in sys.argv[1:]):
    listen = g.port()
    env = g.process_environment({**g.PACE_TRANSPORT, "PACE_IO_BACKEND": "epoll"})
    p = subprocess.Popen([binary, "origin", str(listen), "1", "-", "0", "4096"], stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, env=env, start_new_session=True)
    try:
        g.wait_listening(p, listen)
        load = subprocess.Popen([str(R / B / "pace_http_load"), str(listen), "32", "5000", "200", "4096",
                                 "--measurement-barriers"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        result = {}
        @contextlib.contextmanager
        def snap(pid):
            before = counters(pid); stat = subprocess.Popen(["perf", "stat", "-x,", "-e", "cpu-migrations,context-switches", "-p", str(pid), "-o", "/dev/stdout"], stdout=subprocess.PIPE, text=True)
            yield
            stat.send_signal(signal.SIGINT); out = stat.communicate()[0]
            after = counters(pid)
            result.update(threads=after["threads"], voluntary=after["voluntary"] - before["voluntary"],
                          involuntary=after["involuntary"] - before["involuntary"], perf=[l for l in out.splitlines() if "," in l])
        record, *_ = g.measure_load(load, p.pid, 120, snap)
        print(name, round(record["requests_per_second"]), result)
    finally:
        os.killpg(p.pid, signal.SIGTERM); p.wait()
