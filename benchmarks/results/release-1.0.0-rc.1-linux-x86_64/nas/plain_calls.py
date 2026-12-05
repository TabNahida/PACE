#!/usr/bin/env python3
"""plain_calls.py LIBRARY NAME=GATEWAY...: libc socket and epoll calls per request of the plain HTTP/1 origin path."""
import contextlib, os, signal, struct, subprocess, sys, tempfile
from pathlib import Path
R = Path.home() / "pace-bench/pace-1.0.0-rc.1"
sys.path.insert(0, str(R / "scripts"))
import run_gateway_benchmarks as g
CALLS = ("accept", "accept4", "connect", "recv", "send", "sendmsg", "epoll_ctl", "epoll_wait")
COUNTERS = struct.Struct(f"={len(CALLS)}Q")
B = "build/baseline/linux/x86_64/release"
library = sys.argv[1]
for name, binary in (a.split("=", 1) for a in sys.argv[2:]):
    with tempfile.TemporaryDirectory(dir=Path.home() / "pace-bench/rc1-fix") as temporary:
        counters = Path(temporary) / "counters"; counters.write_bytes(bytes(COUNTERS.size))
        listen = g.port()
        env = {**g.process_environment({**g.PACE_TRANSPORT, "PACE_IO_BACKEND": "epoll"}), "LD_PRELOAD": library,
               "PACE_GATEWAY_COUNTERS": str(counters)}
        p = subprocess.Popen([binary, "origin", str(listen), "1", "-", "0", "4096"], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, env=env, start_new_session=True)
        try:
            g.wait_listening(p, listen)
            load = subprocess.Popen([str(R / B / "pace_http_load"), str(listen), "32", "5000", "200", "4096",
                                     "--measurement-barriers"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True)
            calls = {}
            @contextlib.contextmanager
            def snap(_pid):
                before = COUNTERS.unpack(counters.read_bytes()); yield
                after = COUNTERS.unpack(counters.read_bytes())
                calls.update((c, e - s) for c, s, e in zip(CALLS, before, after))
            record, *_ = g.measure_load(load, p.pid, 120, snap)
            n = record["completed_requests"]
            print(name, {c: round(v / n, 3) for c, v in calls.items() if v})
        finally:
            os.killpg(p.pid, signal.SIGTERM); p.wait()
