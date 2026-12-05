#!/usr/bin/env python3
"""gwcalls.py LIBRARY SCENARIO NAME=FRONTEND...: libc socket and epoll calls per validated request, one worker."""
import contextlib, json, shlex, struct, sys, tempfile
from pathlib import Path
from types import SimpleNamespace
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
sys.path.insert(0, str(R / "scripts"))
from run_gateway_benchmarks import run_trial
CALLS = ("accept", "accept4", "connect", "recv", "send", "sendmsg", "epoll_ctl", "epoll_wait")
COUNTERS = struct.Struct(f"={len(CALLS)}Q")
B = "build/baseline/linux/x86_64/release"
library, scenario = sys.argv[1], sys.argv[2]
for name, binary in (arg.split("=", 1) for arg in sys.argv[3:]):
    with tempfile.TemporaryDirectory(dir=Path.home() / "pace-bench/rc1-fix") as temporary:
        directory = Path(temporary)
        counters = directory / "counters"; counters.write_bytes(bytes(COUNTERS.size))
        launcher = directory / "frontend"
        command = ["env", f"LD_PRELOAD={library}", f"PACE_GATEWAY_COUNTERS={counters}", binary]
        launcher.write_text(f"#!/bin/sh\nexec {shlex.join(command)} \"$@\"\n"); launcher.chmod(0o700)
        calls = {}
        @contextlib.contextmanager
        def snapshot(_pid):
            before = COUNTERS.unpack(counters.read_bytes()); yield
            after = COUNTERS.unpack(counters.read_bytes())
            calls.update((c, e - s) for c, s, e in zip(CALLS, before, after))
        args = SimpleNamespace(pace=str(launcher), baseline=str(launcher), baseline_backend="epoll",
                               origin=str(R / B / "pace_http_gateway"), load=str(R / B / "pace_http_load"),
                               nginx=None, bytes=4096, connections=32, iterations=5000, warmup=200, timeout=120)
        row = run_trial(args, "baseline" if "0.6.1" in name else "epoll", scenario, 1, profile=snapshot)
        n = row["completed_requests"]
        print(name, scenario, {c: round(v / n, 3) for c, v in calls.items() if v})
