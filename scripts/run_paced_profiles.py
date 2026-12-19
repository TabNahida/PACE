#!/usr/bin/env python3
"""Measure HTTP latency and CPU cost at controlled arrival rates."""
import argparse
from collections import Counter
import contextlib
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import signal
import subprocess
import tempfile
import time

from run_gateway_benchmarks import (PACE_TRANSPORT, check_paced_backend, clock_ticks_per_second, nginx_config, paced_config, port, probe,
                                    process_environment, resource_delta, resources, taskset, wait_listening,
                                    wait_load_barrier)

ROOT = Path(__file__).resolve().parents[1]
CERTS = ROOT / "tests/certs"
# Four independent load processes. Each period schedules one operation per stream.
DEFAULT = dict(protocol="http", connections=8, streams=1, period_ms=8, size=4096, upload=0, read_delay_ms=0)
PROFILES = {
    "plain": DEFAULT,
    "tls": DEFAULT | dict(protocol="https"),
    "h2": DEFAULT | dict(protocol="h2", connections=1, streams=8),
    "upload": DEFAULT | dict(upload=262144, period_ms=100),
    "slow": DEFAULT | dict(size=524288, period_ms=500, read_delay_ms=10),
    "persistent": DEFAULT | dict(connections=128, period_ms=10000),
    "static": DEFAULT,
    "static_cached": DEFAULT,
    "proxy_cached": DEFAULT,
}


def servers(profile, directory, listen, workers, origins):
    protocol = PROFILES[profile]["protocol"]
    site = f"127.0.0.1:{listen}"
    cached = profile.endswith("_cached")
    if origins:
        pace = paced_config(listen, workers, origins)
        scenario = "proxy_cached" if cached else "proxy_site"
    else:
        scenario = profile
        pace = (f'listen = "{site}"\nworkers = {workers}\nmax_requests_per_connection = 10000000\n'
                '[[site]]\nhosts = ["localhost"]\n[[site.files]]\nprefix = "/"\ndirectory = "public"\n')
    if cached:
        pace += "cache_bytes = 67108864\n"
    nginx = nginx_config(directory, listen, workers, scenario, origins)
    if scenario != "proxy_site":
        nginx = nginx.replace(f"server {{ listen {site} reuseport; location /",
                              f"server {{ listen {site} default_server reuseport; return 404; }}\n"
                              f"    server {{ listen {site}; server_name localhost; location /")
    if protocol != "http":
        cert, key = CERTS / "localhost.pem", CERTS / "localhost-key.pem"
        pace = pace.replace("[[site]]", f'[tls]\ncertificate = "{cert}"\nkey = "{key}"\n[[site]]')
        tls = f'    ssl_certificate "{cert}";\n    ssl_certificate_key "{key}";\n    ssl_protocols TLSv1.3;\n'
        if protocol == "h2":
            tls += "    http2 on;\n"
        nginx = nginx.replace("http {\n", "http {\n" + tls)
        nginx = nginx.replace(f"listen {site}", f"listen {site} ssl")
    if profile == "upload":
        nginx = nginx.replace("proxy_pass http://origin;", "proxy_pass http://origin;\n            proxy_request_buffering off;")
    return pace, nginx


def summarize(clients, seconds, settings):
    expected = (seconds * 1000 // settings["period_ms"]) * settings["connections"] * settings["streams"]
    if len(clients) != 4 or not expected:
        raise ValueError("invalid client group or duration")
    out = {"completed": expected * len(clients), "dials": sum(r["dials"] for r in clients)}
    for client in clients:
        if client["seconds"] < seconds or client["completed"] != expected or client["dials"] != settings["connections"]:
            raise ValueError(f"persistent connection or arrival count changed: {client['dials']}, {client['completed']}")
    for name in ("service_us", "scheduled_us"):
        hist = Counter()
        for client in clients:
            values = client.pop(name)
            if any(int(t) < 0 or n <= 0 for t, n in values.items()) or sum(values.values()) != expected:
                raise ValueError("incomplete latency histogram")
            hist.update({int(t): n for t, n in values.items()})
        cumulative = 0
        result = {}
        for t, n in sorted(hist.items()):
            cumulative += n
            for percentile in (50, 95, 99):
                if cumulative >= math.ceil(out["completed"] * percentile / 100):
                    result.setdefault(f"p{percentile}", t)
        out[name] = result
    return out


def backend_list(profile, local=False):
    if local:
        return ["kqueue" if platform.system() == "Darwin" else "epoll"]
    shared = ["epoll", "io_uring", "nginx"]
    if profile in ("plain", "tls", "h2", "upload", "slow", "persistent"):
        shared.append("pingora")
    return shared


def pingora_command(binary, listen, workers, origins, protocol):
    command = [binary, listen, workers, *origins]
    if protocol != "http":
        command += [{"https": "--tls", "h2": "--h2"}[protocol], CERTS / "localhost.pem", CERTS / "localhost-key.pem"]
    return command


def launch(command, processes, cpus, env, log=None):
    kwargs = {"stderr": subprocess.STDOUT, "stdout": log} if log else {
        "stdin": subprocess.PIPE, "stdout": subprocess.PIPE, "stderr": subprocess.PIPE}
    proc = subprocess.Popen(taskset(list(map(str, command)), cpus), start_new_session=True, text=True,
                            env=process_environment(env), **kwargs)
    processes.append(proc)
    return proc


def finish(proc):
    if proc.poll() is None:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(proc.pid, signal.SIGTERM)
        try:
            proc.wait(timeout=4)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()
    for pipe in (proc.stdin, proc.stdout, proc.stderr):
        if pipe:
            pipe.close()


def counts(origins):
    rows = [probe(p, "localhost", "/count", 200).split() for p in origins]
    return [{"requests": int(requests), "connections": int(sockets)} for requests, sockets in rows]


def check_counts(profile, config, completed, warmed, totals):
    """Account for every forwarded request and new connection after setup."""
    expected = 0 if profile.startswith("static") else 2
    if len(warmed) != expected or len(totals) != expected:
        raise ValueError("wrong number of origins")
    if not expected:
        return None
    for start, end in zip(warmed, totals):
        if not 0 <= start["connections"] <= start["requests"] or (start["requests"] and not start["connections"]):
            raise ValueError("invalid warmup counters")
        if not 0 <= end["connections"] - start["connections"] <= end["requests"] - start["requests"]:
            raise ValueError("invalid origin reuse counters")
        if end["requests"] and not end["connections"]:
            raise ValueError("missing origin connections")
    warm = sum(r["requests"] for r in warmed)
    forwarded = sum(r["requests"] for r in totals) - warm
    warm_count = 4 * config["connections"] * config["streams"]
    if profile == "proxy_cached":
        if not 0 < warm <= warm_count or not 0 <= forwarded <= completed:
            raise ValueError("incorrect cache fill count")
        return 1 - forwarded / completed
    if warm != warm_count or forwarded != completed or any(end["requests"] == start["requests"]
                                                          for start, end in zip(warmed, totals)):
        raise ValueError(f"incorrect origin counts: {warmed}, {totals}, {completed}")
    return None


def trial(args, name, backend, workers):
    config = PROFILES[name]
    if args.local and name == "persistent":
        config = config | dict(connections=8, period_ms=500)
    procs, clients, origins, servers_by_role = [], [], [], {}
    with tempfile.TemporaryDirectory(prefix="pace-profiles-") as tmp, tempfile.TemporaryFile(mode="w+t") as log:
        directory = Path(tmp)
        (directory / "public").mkdir()
        (directory / "public/data.bin").write_bytes(b"x" * config["size"])

        def start(role, command, cpus, env):
            proc = launch(command, procs, None if args.local else cpus, env, log)
            servers_by_role[role] = proc
            return proc

        try:
            common = ["-upload", config["upload"], "-bytes", config["size"]]
            if not name.startswith("static"):
                for i in range(2):
                    number = port()
                    origin = start("origin" + str(i), [args.traffic, "-origin", "-port", number, *common],
                                   [4 + i*2, 5 + i*2], {"GOMAXPROCS": "2"})
                    wait_listening(origin, number)
                    origins.append(number)
            listen = port()
            pace, nginx = servers(name, directory, listen, workers, origins)
            env = {}
            if backend == "pingora":
                command = pingora_command(args.pingora, listen, workers, origins, config["protocol"])
                conf = "pingora-peer " + " ".join(map(str, command[1:]))
            elif backend == "nginx":
                path = directory / "nginx.conf"
                path.write_text(nginx)
                command = [args.nginx, "-p", directory, "-c", path]
                conf = nginx
            else:
                path = directory / "pace.toml"
                path.write_text(pace)
                command = [args.paced, "run", "-c", path]
                env = PACE_TRANSPORT | {"PACE_IO_BACKEND": backend}
                conf = pace
            frontend = start("frontend", command, list(range(workers)), env)
            wait_listening(frontend, listen)
            for index in range(4):
                load = [args.traffic, "-port", listen, *common, "-protocol", config["protocol"], "-ca", CERTS / "ca.pem",
                        "-connections", config["connections"], "-streams", config["streams"], "-seconds", args.seconds,
                        "-period-ms", config["period_ms"], "-read-delay-ms", config["read_delay_ms"]]
                proc = launch(load, procs, None if args.local else [8+index], {"GOMAXPROCS": "1"})
                clients.append(proc)
                servers_by_role[f"client{index}"] = proc
            for proc in clients:
                wait_load_barrier(proc, "READY", 35)
            fds = None
            if not args.local and backend in ("epoll", "io_uring"):
                fds = check_paced_backend(frontend.pid, backend, workers)
            warmed = counts(origins)
            before = {} if args.local else {k: resources(p.pid) for k, p in servers_by_role.items()}
            start_time = time.monotonic()
            for proc in clients:
                proc.stdin.write("G")
                proc.stdin.flush()
            for proc in clients:
                wait_load_barrier(proc, "MEASURED", args.seconds + 30)
            elapsed = time.monotonic() - start_time
            after = {} if args.local else {k: resources(p.pid) for k, p in servers_by_role.items()}
            totals = counts(origins)
            rows = []
            for proc in clients:
                data, err = proc.communicate("F", timeout=10)
                if proc.returncode:
                    raise RuntimeError(err)
                rows.append(json.loads(data))
            result = summarize(rows, args.seconds, config)
            hits = check_counts(name, config, result["completed"], warmed, totals)
            usage = {}
            for role in before:
                minimum = workers + 1 if role == "frontend" and backend == "nginx" else 1
                item = resource_delta(before[role], after[role], servers_by_role[role].pid, minimum)
                if not item["resource_measurement"]["valid"]:
                    raise RuntimeError(f"invalid {role} counters: {item}")
                usage[role] = dict(cpu_seconds=item["server_cpu_seconds"], processes=len(after[role]),
                                   peak_rss_bytes=item["server_process_high_water_rss_bytes"])
            result.update(profile=name, settings=config, frontend=backend, workers=workers, elapsed=elapsed,
                          validated=True, errors=0, clients=rows, usage=usage, origin_warmup=warmed, origin_totals=totals,
                          proxy_hit_rate=hits, descriptors=fds, config=conf.replace(tmp, "$TMP").replace(str(ROOT), "$PACE"))
            return result
        except Exception:
            log.seek(0)
            print(log.read()[-1200:])
            raise
        finally:
            for proc in reversed(procs):
                finish(proc)


def sequence(names, workers, repeats, local):
    for name in names:
        choices = backend_list(name, local)
        for count in workers:
            for index in range(repeats):
                pos = index % len(choices)
                for backend in choices[pos:] + choices[:pos]:
                    yield name, backend, count, index + 1


def arguments(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--paced", type=Path, required=True, help="Build with TLS, HTTP/2 and Linux io_uring")
    parser.add_argument("--traffic", type=Path, required=True)
    parser.add_argument("--nginx", type=Path, default=Path("/usr/sbin/nginx"))
    parser.add_argument("--pingora", type=Path,
                        default=ROOT / "benchmarks/pingora/target/release/pingora-peer",
                        help="Use cargo build --locked --release --features tls for the HTTPS profiles")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--profiles", nargs="+", default=list(PROFILES), choices=PROFILES)
    parser.add_argument("--workers", type=int, choices=(1, 4), nargs="+", default=[4])
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--local", action="store_true", help="Functional smoke test with only paced and no affinity")
    parser.add_argument("--resume", action="store_true")
    args = parser.parse_args(argv)
    if args.repeats < 1 or args.seconds < 1 or args.seconds > 45:
        parser.error("require positive repeats and 1 to 45 seconds per run")
    if len(set(args.profiles)) != len(args.profiles) or len(set(args.workers)) != len(args.workers):
        parser.error("do not repeat a profile or worker count")
    if not args.local and not set(range(12)).issubset(os.sched_getaffinity(0)):
        parser.error("use a Linux guest with CPUs 0 to 11 or --local")
    if not args.local and "persistent" in args.profiles and args.seconds % 10:
        parser.error("persistent connections require a duration divisible by ten")
    return args


def main():
    args = arguments()
    binaries = ["paced", "traffic"]
    if not args.local:
        binaries.append("nginx")
        if any("pingora" in backend_list(name) for name in args.profiles):
            binaries.append("pingora")
    files = {k: getattr(args, k).resolve() for k in binaries}
    files.update(runner=Path(__file__), load_source=ROOT / "benchmarks/gateway_profiles/traffic.go",
                 shared=ROOT / "scripts/run_gateway_benchmarks.py")
    plan = dict(local=args.local, seconds=args.seconds, repeats=args.repeats, workers=args.workers,
                profiles=args.profiles, platform=platform.platform(), clock_ticks_per_second=clock_ticks_per_second(),
                go_version=subprocess.check_output([args.traffic, "-version"], text=True).strip(),
                transport={k: v for k, v in PACE_TRANSPORT.items() if k != "PACE_IO_BACKEND"},
                affinity=None if args.local else dict(frontend=[0, 1, 2, 3], origins=[[4, 5], [6, 7]], clients=[8, 9, 10, 11]),
                sha256={k: hashlib.sha256(v.read_bytes()).hexdigest() for k, v in files.items()},
                paced=json.loads(subprocess.check_output([args.paced, "--features"])))
    data = {"plan": plan, "trials": []}
    path = args.output
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file():
        if not args.resume:
            parser.error("use --resume or a new output file")
        data = json.loads(path.read_text())
        if plan != data["plan"]:
            parser.error("settings or binaries changed since the interrupted run")
    jobs = list(sequence(args.profiles, args.workers, args.repeats, args.local))
    if len(data["trials"]) > len(jobs):
        parser.error("unexpected extra trials")
    for i, (name, backend, workers, index) in enumerate(jobs):
        if i < len(data["trials"]):
            old = data["trials"][i]
            if not old["validated"] or (old["profile"], old["frontend"], old["workers"], old["trial"]) != jobs[i]:
                parser.error("unexpected trial in resume file")
            continue
        result = trial(args, name, backend, workers)
        result["trial"] = index
        data["trials"].append(result)
        tmp = path.with_name(path.name + ".tmp")
        tmp.write_text(json.dumps(data, sort_keys=True, indent=2) + "\n")
        tmp.replace(path)
        print(f"{i+1}/{len(jobs)} {name} {backend} w{workers} n{index} p99={result['service_us']['p99']} µs", flush=True)


if __name__ == "__main__":
    main()
