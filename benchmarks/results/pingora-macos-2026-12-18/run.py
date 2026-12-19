"""Run from the benchmark directory. All listeners use loopback."""
import hashlib
import json
from pathlib import Path
import platform
import socket
import subprocess
import sys
import time
from contextlib import ExitStack, contextmanager

PACE = sys.argv[1]
PINGORA = "target/release/pingora-peer"
LOAD = "./load"
BODY = "4096"


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return str(sock.getsockname()[1])


@contextmanager
def server(command, listen):
    with subprocess.Popen(command) as process:
        try:
            for _ in range(200):
                if process.poll() is not None:
                    raise RuntimeError(f"server exited: {command}")
                try:
                    with socket.create_connection(("127.0.0.1", int(listen)), .2):
                        break
                except OSError:
                    time.sleep(.02)
            else:
                raise TimeoutError(command)
            yield
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()


def trial(name, iterations):
    with ExitStack() as stack:
        origins = []
        for _ in range(1 if name == "direct" else 2):
            origin = port()
            stack.enter_context(server([PACE, "origin", origin, "1", "-", "0", BODY], origin))
            origins.append(origin)
        listen = port()
        if name in ("pace", "site"):
            urls = ",".join(f"http://127.0.0.1:{p}" for p in origins)
            stack.enter_context(server([PACE, "site" if name == "site" else "proxy", listen, "1", urls, "0", BODY], listen))
        elif name == "pingora":
            stack.enter_context(server([PINGORA, listen, *origins], listen))
        else:
            listen = origins[0]
        result = json.loads(subprocess.check_output(
            [LOAD, listen, "32", str(iterations), "200", BODY], timeout=90))
        if not result["validated"] or result["completed_requests"] != 32 * iterations:
            raise RuntimeError(result)
        return dict(frontend=name, **result)


def version(*cmd):
    return subprocess.check_output(cmd, text=True).splitlines()[0]


if __name__ == "__main__":
    smoke = "--smoke" in sys.argv
    data = dict(platform=platform.platform(), cpu=version("sysctl", "-n", "machdep.cpu.brand_string"),
                clang=version("clang++", "--version"), rust=version("rustc", "--version"),
                sha256={Path(f).name: hashlib.sha256(Path(f).read_bytes()).hexdigest()
                        for f in [PACE, PINGORA, LOAD, "Cargo.lock", "src/main.rs", "run.py", "http_load.cpp"]},
                warmup_per_connection=200, trials=[])
    for i in range(1 if smoke else 8):
        order = ["pace", "pingora", "site", "direct"]
        if i >= 4:
            order.reverse()
        order = order[i % 4:] + order[:i % 4]
        for name in order:
            record = trial(name, 100 if smoke else 5000)
            print(name, record["requests_per_second"], record["p99_us"], flush=True)
            data["trials"].append(dict(round=i + 1, **record))
    if not smoke:
        Path("run.json").write_text(json.dumps(data, indent=2) + "\n")
