"""Rotate paced variants under two independent synchronized loopback clients."""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
import run_gateway_benchmarks as bench


def thread_ticks(pid):
    tasks = Path(f"/proc/{pid}/task")
    ticks = {}
    for entry in tasks.iterdir():
        fields = (entry / "stat").read_text().rsplit(")", 1)[1].split()
        ticks[entry.name] = int(fields[11]) + int(fields[12])
    return ticks


def trial(args, name, workers, connections, directory):
    servers, clients, origins = [], [], []

    def serve(command, port, cpus, env):
        log = directory / f"{port}.log"
        with log.open("w") as output:
            process = subprocess.Popen(bench.taskset(command, cpus), start_new_session=True,
                                       stdout=output, stderr=subprocess.STDOUT, env=bench.process_environment(env))
        servers.append(process)
        bench.wait_listening(process, port)
        return log

    try:
        for mask in ([4, 5], [6, 7]):
            port = bench.port()
            log = serve([args.pace, "counted-origin", str(port), "2", "-", "0", "4096"],
                        port, mask, bench.PACE_TRANSPORT)
            bench.wait_worker_backends(servers[-1], log, "epoll", 2)
            origins.append(port)
        port = bench.port()
        backend = "epoll" if name.startswith("epoll") else "io_uring"
        env = {**bench.PACE_TRANSPORT, "PACE_IO_BACKEND": backend}
        if name in ("readiness", "multishot"):
            env["PACE_URING_MODE"] = name
        conf = directory / "pace.toml"
        config = bench.paced_config(port, workers, origins)
        admin = None
        if name.endswith(("-metrics", "-log")):
            admin = bench.port()
            while admin == port:
                admin = bench.port()
            config += f'\n[observability]\nlisten = "127.0.0.1:{admin}"\n'
            if name.endswith("-log"):
                config += 'access_log = "access.jsonl"\n'
        conf.write_text(config)
        log = serve([args.variants[name], "run", "-c", str(conf)], port, list(range(workers)), env)
        pid = servers[-1].pid
        bench.probe(port, "unmatched.invalid", "/data.bin", 404)
        fds = bench.check_paced_backend(pid, backend, workers)
        for cpu in (8, 9):
            command = [args.load, str(port), str(connections // 2), "1", "200", "4096",
                       "--measurement-barriers", str(args.seconds)]
            clients.append(subprocess.Popen(bench.taskset(command, [cpu]), text=True, stdin=subprocess.PIPE,
                                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                            env=bench.process_environment({})))
        for client in clients:
            bench.wait_load_barrier(client, "READY", 30)
        before = thread_ticks(pid)
        start = time.monotonic()
        for client in clients:
            client.stdin.write("G")
            client.stdin.flush()
        for client in clients:
            bench.wait_load_barrier(client, "MEASURED", args.seconds + 30)
        elapsed = time.monotonic() - start
        after = thread_ticks(pid)
        records = []
        for client in clients:
            out, err = client.communicate("F", timeout=30)
            if client.returncode:
                raise RuntimeError(err)
            row = json.loads(out)
            if not row["validated"] or row["elapsed_seconds"] < args.seconds:
                raise ValueError(row)
            records.append(row)
        requests = sum(row["completed_requests"] for row in records)
        counts = [int(bench.probe(p, "localhost", "/count", 200)) for p in origins]
        bench.check_origins(counts, requests + connections * 200)
        if after.keys() != before.keys():
            raise RuntimeError("frontend threads changed")
        cpu = [(after[t] - before[t]) / os.sysconf("SC_CLK_TCK") for t in after]
        scrape = {}
        if admin:
            for line in bench.probe(admin, "localhost", "/metrics", 200).decode().splitlines():
                if line.startswith(("paced_access_log_", 'paced_requests_total{site="localhost"')):
                    key, value = line.rsplit(" ", 1)
                    scrape[key] = int(value)
            if scrape['paced_requests_total{site="localhost",status="2xx"}'] != sum(counts):
                raise ValueError("incomplete site metrics")
        servers[-1].terminate()
        if servers[-1].wait(timeout=5) != 0:
            raise RuntimeError(log.read_text())
        counters = [list(map(int, line.split()[1:])) for line in log.read_text().splitlines()
                    if line.startswith("ring ")]
        if name.endswith("-log"):
            with (directory / "access.jsonl").open("rb") as stream:
                written = sum(1 for _ in stream)
            if written + scrape["paced_access_log_dropped_total"] != sum(counts) + 1:
                raise ValueError("incomplete log accounting")
            scrape["written"] = written
        return dict(name=name, workers=workers, connections=connections, clients=records, elapsed=elapsed,
                    requests=requests, rps=requests / elapsed, origin_counts=counts, thread_cpu=cpu,
                    cpu_us=sum(cpu) * 1e6 / requests, rings=counters, fds=fds, scrape=scrape)
    finally:
        for client in clients:
            if client.poll() is None:
                client.kill()
                client.communicate()
        for server in reversed(servers):
            if server.poll() is None:
                os.killpg(server.pid, signal.SIGTERM)
                try:
                    server.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(server.pid, signal.SIGKILL)
                    server.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pace", default="build/linux/arm64/release/pace_http_gateway")
    parser.add_argument("--load", default="build/linux/arm64/release/pace_http_load")
    parser.add_argument("--variants", nargs="+", required=True, help="name=path, epoll* selects epoll")
    parser.add_argument("--cases", nargs="+", default=["1x32", "4x32", "4x128"])
    parser.add_argument("--seconds", type=int, default=3)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.variants = dict(v.split("=", 1) for v in args.variants)
    binaries = {**args.variants, "pace": args.pace, "load": args.load}
    result = dict(seconds=args.seconds, binary_sha256={k: bench.digest(p) for k, p in binaries.items()}, trials=[])
    names = list(args.variants)
    for case in args.cases:
        workers, connections = map(int, case.split("x"))
        if connections % 2 or workers not in range(1, 5):
            parser.error("use even connections with 1–4 workers")
        for index in range(args.repeats):
            offset = index % len(names)
            for name in names[offset:] + names[:offset]:
                with tempfile.TemporaryDirectory() as temp:
                    row = trial(args, name, workers, connections, Path(temp))
                row["trial"] = index + 1
                result["trials"].append(row)
                print(case, index + 1, name, round(row["rps"]), round(row["cpu_us"], 2), row["rings"], flush=True)
                args.output.write_text(json.dumps(result, indent=2) + "\n")
