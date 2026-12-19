"""Short four-worker sensitivity check with two independent, synchronized clients."""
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

BACKENDS = ["paced-epoll", "paced-io_uring", "nginx", "pingora"]
CPUS = {"frontend": [0, 1, 2, 3], "origins": [4, 5], "clients": [7, 8]}


def trial(args, name, directory):
    servers, clients, ports = [], [], []

    def serve(command, port, cpus, env):
        log = directory / f"{port}.log"
        with log.open("w") as output:
            process = subprocess.Popen(bench.taskset(command, cpus), start_new_session=True,
                                       stdout=output, stderr=subprocess.STDOUT, env=bench.process_environment(env))
        servers.append(process)
        bench.wait_listening(process, port)
        return log

    try:
        for cpu in CPUS["origins"]:
            port = bench.port()
            log = serve([args.pace, "counted-origin", str(port), "1", "-", "0", "4096"],
                        port, [cpu], bench.PACE_TRANSPORT)
            bench.wait_worker_backends(servers[-1], log, "epoll", 1)
            ports.append(port)
        port = bench.port()
        env = {}
        if name.startswith("paced-"):
            backend = name.removeprefix("paced-")
            env = {**bench.PACE_TRANSPORT, "PACE_IO_BACKEND": backend}
            conf = directory / "pace.toml"
            conf.write_text(bench.paced_config(port, 4, ports))
            command = [args.paced, "run", "-c", str(conf)]
        elif name == "nginx":
            conf = directory / "nginx.conf"
            conf.write_text(bench.nginx_config(directory, port, 4, "proxy_site", ports))
            command = [args.nginx, "-p", str(directory), "-c", str(conf)]
        else:
            command = [args.pingora, str(port), "4", *map(str, ports)]
        serve(command, port, CPUS["frontend"], env)
        bench.probe(port, "unmatched.invalid", "/data.bin", 404)
        if env:
            bench.check_paced_backend(servers[-1].pid, backend, 4)
        for cpu in CPUS["clients"]:
            command = [args.load, str(port), "16", "1", "200", "4096", "--measurement-barriers", "3"]
            clients.append(subprocess.Popen(bench.taskset(command, [cpu]), text=True, stdin=subprocess.PIPE,
                                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                            env=bench.process_environment({})))
        for client in clients:
            bench.wait_load_barrier(client, "READY", 30)
        before = [bench.resources(p.pid) for p in servers]
        start = time.monotonic()
        for client in clients:
            client.stdin.write("G")
            client.stdin.flush()
        for client in clients:
            bench.wait_load_barrier(client, "MEASURED", 30)
        elapsed = time.monotonic() - start
        after = [bench.resources(p.pid) for p in servers]
        records = []
        for client in clients:
            out, err = client.communicate("F", timeout=30)
            if client.returncode:
                raise RuntimeError(err)
            row = json.loads(out)
            if not row["validated"] or row["elapsed_seconds"] < 3 or row["completed_requests"] < 16:
                raise ValueError(row)
            records.append(row)
        requests = sum(row["completed_requests"] for row in records)
        counts = [int(bench.probe(p, "localhost", "/count", 200)) for p in ports]
        bench.check_origins(counts, requests + 32 * 200)
        cpu = []
        for i, process in enumerate(servers):
            delta = bench.resource_delta(before[i], after[i], process.pid, 5 if i == 2 and name == "nginx" else 1)
            if not delta["resource_measurement"]["valid"]:
                raise RuntimeError(delta)
            cpu.append(delta["server_cpu_seconds"])
        return dict(backend=name, clients=records, elapsed_seconds=elapsed, requests_per_second=requests / elapsed,
                    origin_counts=counts, origin_cpu_seconds=cpu[:2], frontend_cpu_seconds=cpu[2])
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
    binaries = ["pace", "load", "paced", "nginx", "pingora"]
    for binary in binaries:
        parser.add_argument("--" + binary, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(affinity=CPUS, binary_sha256={k: bench.digest(getattr(args, k)) for k in binaries}, trials=[])
    for index in range(5):
        offset = index % len(BACKENDS)
        for backend in BACKENDS[offset:] + BACKENDS[:offset]:
            with tempfile.TemporaryDirectory() as temp:
                row = trial(args, backend, Path(temp))
            row["trial"] = index + 1
            result["trials"].append(row)
            print(index + 1, backend, round(row["requests_per_second"]), flush=True)
            args.output.write_text(json.dumps(result, indent=2) + "\n")
