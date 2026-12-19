#!/usr/bin/env python3
"""Local Linux HTTP comparison with PACE, paced, nginx and Pingora. Emit validated trials."""
import argparse
from contextlib import nullcontext
import hashlib
import http.client
import json
import os
from pathlib import Path
import platform
import selectors
import signal
import socket
import statistics
import subprocess
import tempfile
import time

from benchmark_source import source_revision


PACE_TRANSPORT = {
    "PACE_IO_BACKEND": "epoll",
    "PACE_URING_MODE": "completion",
    "PACE_URING_ACCEPT": "multishot",
    "PACE_TCP_ZEROCOPY": "off",
    "PACE_QUIC_UDP": "offload",
    "PACE_IOCP_MODE": "completion",
}



def clock_ticks_per_second():
    """/proc CPU times are in clock ticks. Measurements run on Linux; other hosts only run the unit tests."""
    return os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 100

def process_environment(settings):
    return {key: value for key, value in os.environ.items() if key not in PACE_TRANSPORT} | settings


def cpu_list(value):
    try:
        cpus = [int(cpu) for cpu in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected a comma-separated list of CPU numbers") from error
    if min(cpus) < 0 or len(set(cpus)) != len(cpus):
        raise argparse.ArgumentTypeError("CPU numbers must be nonnegative and unique")
    return cpus


def add_affinity_arguments(parser):
    parser.add_argument("--frontend-cpus", type=cpu_list, help="CPU list, one entry per possible frontend worker")
    parser.add_argument("--origin-cpus", type=cpu_list, nargs=2, metavar=("FIRST", "SECOND"),
                        help="Two disjoint CPU lists, one for each origin")
    parser.add_argument("--load-cpus", type=cpu_list, help="CPU list for the load generator")


def cpu_affinity(args, workers, proxy):
    frontend = getattr(args, "frontend_cpus", None)
    origins = getattr(args, "origin_cpus", None)
    load = getattr(args, "load_cpus", None)
    if frontend is None and origins is None and load is None:
        return None
    if frontend is None or len(frontend) < workers or load is None or (proxy and origins is None):
        raise ValueError("pinning requires a CPU per frontend worker, both proxy origin lists and a load CPU list")
    if origins and any(len(cpus) < 2 for cpus in origins):
        raise ValueError("pinning requires at least two CPUs per origin")
    groups = [frontend, *(origins or []), load]
    assigned = [cpu for group in groups for cpu in group]
    if len(set(assigned)) != len(assigned):
        raise ValueError("frontend, origin and load CPU lists must be disjoint")
    if not set(assigned) <= os.sched_getaffinity(0):
        raise ValueError("CPU lists must be within the runner's CPU affinity")
    return {"frontend": frontend[:workers], "origins": origins if proxy else None, "load": load}


def taskset(command, cpus):
    if cpus is None:
        return command
    return ["taskset", "-c", ",".join(map(str, cpus)), *command]


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_listening(process, number):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if process.poll() is not None:
            raise RuntimeError(f"server exited: {process.args}")
        try:
            with socket.create_connection(("127.0.0.1", number), timeout=.1):
                return
        except OSError:
            time.sleep(.02)
    raise TimeoutError("server startup")


def resources(session, proc=Path("/proc")):
    # Each frontend starts a new session. Include its workers even if an intermediate
    # parent exits, and distinguish reused PIDs using the process start time.
    processes = {}
    for root in proc.iterdir():
        if not root.name.isdecimal():
            continue
        try:
            fields = (root / "stat").read_bytes().rsplit(b") ", 1)[1].split()
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
        if int(fields[3]) != session:
            continue
        try:
            status = (root / "status").read_text().splitlines()
            memory = next(int(line.split()[1]) * 1024 for line in status if line.startswith("VmHWM:"))
        except (OSError, StopIteration):
            memory = None
        processes[int(root.name)] = {
            "start_ticks": int(fields[19]),
            "cpu_ticks": int(fields[11]) + int(fields[12]),
            "reaped_cpu_ticks": int(fields[13]) + int(fields[14]),
            "high_water_rss_bytes": memory,
        }
    return processes


def resource_delta(before, after, frontend, minimum_processes):
    measurement = {"valid": False, "before": before, "after": after, "clock_ticks_per_second": clock_ticks_per_second()}
    values = {"resource_measurement": measurement, "server_cpu_seconds": None,
              "server_process_high_water_rss_bytes": None}
    if frontend not in before or frontend not in after or min(len(before), len(after)) < minimum_processes:
        measurement["reason"] = "missing frontend or workers"
    elif before.keys() != after.keys() or any(before[pid]["start_ticks"] != row["start_ticks"]
                                               for pid, row in after.items()):
        measurement["reason"] = "frontend process set changed"
    elif any(row["high_water_rss_bytes"] is None for snapshot in (before, after) for row in snapshot.values()):
        measurement["reason"] = "incomplete frontend process snapshot"
    elif any(row["cpu_ticks"] < before[pid]["cpu_ticks"] or row["reaped_cpu_ticks"] != before[pid]["reaped_cpu_ticks"]
             for pid, row in after.items()):
        measurement["reason"] = "frontend counters reset or a child was reaped"
    else:
        measurement["valid"] = True
        ticks = sum(row["cpu_ticks"] - before[pid]["cpu_ticks"] for pid, row in after.items())
        values["server_cpu_seconds"] = ticks / measurement["clock_ticks_per_second"]
        values["server_process_high_water_rss_bytes"] = sum(row["high_water_rss_bytes"] for row in after.values())
    return values


def host_snapshot():
    ticks = list(map(int, Path("/proc/stat").read_text().splitlines()[0].split()[1:9]))
    return {"load_average": list(os.getloadavg()), "total_ticks": sum(ticks), "idle_ticks": ticks[3] + ticks[4]}


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def source_hashes(source):
    paths = {path.relative_to(source).as_posix(): digest(path)
             for root in ("src", "include", "benchmarks", "xmake", "apps") for path in sorted((source / root).rglob("*"))
             if path.suffix in (".cpp", ".hpp", ".lua", ".rs", ".toml", ".lock") and "target" not in path.parts}
    if (source / "xmake.lua").is_file():
        paths["xmake.lua"] = digest(source / "xmake.lua")
    return paths


def validate_worker_backends(line, requested, workers, legacy=False):
    fields = line.split()
    # Gateways before 1.0, run as --baseline in release comparisons, print only the backend they probed.
    if legacy and fields == [requested]:
        return fields
    if fields != ["workers", *([requested] * workers)]:
        raise ValueError(f"expected {workers} serving workers on {requested}; got {line.strip()!r}")
    return fields[1:]


def wait_worker_backends(process, log_path, requested, workers, legacy=False):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        if process.poll() is not None:
            raise RuntimeError(f"server exited: {process.args}")
        with log_path.open() as log:
            line = log.readline()
        if line.endswith("\n"):
            return validate_worker_backends(line, requested, workers, legacy)
        time.sleep(.02)
    raise TimeoutError("serving worker backend report")


def nginx_config(directory, listen, workers, scenario, upstreams):
    cache = scenario.endswith("cached")
    proxy = scenario.startswith("proxy")
    head = f'''daemon off;
master_process on;
pid {directory}/nginx.pid;
error_log {directory}/error.log warn;
worker_processes {workers};
events {{ worker_connections 8192; }}
http {{
    access_log off;
    default_type application/octet-stream;
    sendfile on;
    tcp_nodelay on;
    keepalive_timeout 60;
    keepalive_requests 10000000;
    client_body_temp_path {directory}/body;
    proxy_temp_path {directory}/proxy_temp;
    fastcgi_temp_path {directory}/fastcgi_temp;
    uwsgi_temp_path {directory}/uwsgi_temp;
    scgi_temp_path {directory}/scgi_temp;
'''
    if proxy:
        head += "    upstream origin {\n" + "".join(f"        server 127.0.0.1:{p} max_fails=1 fail_timeout=1s;\n" for p in upstreams) + "        keepalive 256;\n    }\n"
        if scenario in ("proxy_site", "proxy_fixed"):
            head = head.replace("keepalive 256;", "keepalive 256; keepalive_requests 10000000;")
        if cache:
            head += f"    proxy_cache_path {directory}/cache levels=1:2 keys_zone=responses:8m max_size=64m inactive=60s;\n"
        location = '''proxy_pass http://origin;
            proxy_http_version 1.1;
            proxy_set_header Connection "";
            proxy_next_upstream off;
            proxy_buffering on;
            proxy_buffers 8 64k;
            proxy_busy_buffers_size 128k;
            proxy_max_temp_file_size 0;
            proxy_connect_timeout 30s;
            proxy_read_timeout 30s;'''
        if cache:
            location += '\n            proxy_cache responses;\n            proxy_cache_valid 200 60s;'
    else:
        location = f"root {directory}/public;"
        if cache:
            location += "\n            open_file_cache max=1024 inactive=60s;\n            open_file_cache_valid 60s;"
    if scenario == "proxy_site":
        head += f"    server {{ listen 127.0.0.1:{listen} default_server reuseport; return 404; }}\n"
        return head + f"    server {{ listen 127.0.0.1:{listen}; server_name localhost; location / {{ {location} }} }}\n}}\n"
    return head + f"    server {{ listen 127.0.0.1:{listen} reuseport; location / {{ {location} }} }}\n}}\n"


def paced_config(listen, workers, origins):
    urls = [f"http://127.0.0.1:{port}" for port in origins]
    return f"""listen = "127.0.0.1:{listen}"
workers = {workers}
max_requests_per_connection = 10000000

[[site]]
hosts = ["localhost"]
[[site.proxy]]
prefix = "/"
upstreams = {json.dumps(urls)}
max_connections = 1024
max_idle_connections = 256
"""


def probe(port, host, path, status):
    client = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        client.request("GET", path, headers={"Host": host})
        reply = client.getresponse()
        if reply.status != status:
            raise ValueError(f"{host}{path} expected {status}, got {reply.status}")
        return reply.read()
    finally:
        client.close()


def check_origins(counts, expected):
    if len(counts) != 2 or min(counts) <= 0 or sum(counts) != expected:
        raise ValueError(f"origin request counts {counts}, expected {expected} across two origins")


def check_paced_backend(pid, requested, workers):
    # Verify descriptors in the serving process. Do not mistake a requested ring for an active one.
    links = []
    for fd in Path(f"/proc/{pid}/fd").iterdir():
        try:
            links.append(os.readlink(fd))
        except FileNotFoundError:
            continue
    rings = sum("io_uring" in link for link in links)
    polls = sum("eventpoll" in link for link in links)
    if (requested == "io_uring" and rings < workers) or (requested == "epoll" and (rings or polls < workers)):
        raise ValueError(f"expected {workers} {requested} workers, saw {rings} io_uring and {polls} epoll FDs")
    return {"io_uring_fds": rings, "epoll_fds": polls}


def wait_load_barrier(load, expected, timeout):
    with selectors.DefaultSelector() as selector:
        selector.register(load.stdout, selectors.EVENT_READ)
        if not selector.select(timeout):
            raise TimeoutError(f"waiting for load generator: {expected}")
    line = load.stdout.readline()
    if line != expected + "\n":
        if not line:
            _, error = load.communicate(timeout=timeout)
            raise RuntimeError(f"load generator exited before {expected}: {error}")
        raise RuntimeError(f"expected load generator marker {expected}, got {line.strip()!r}")


def measure_load(load, pid, timeout, profile):
    wait_load_barrier(load, "READY", timeout)
    with profile(pid) if profile else nullcontext():
        host_before = host_snapshot()
        before = resources(pid)
        load.stdin.write("G")
        load.stdin.flush()
        wait_load_barrier(load, "MEASURED", timeout)
        after = resources(pid)
        host_after = host_snapshot()
    # Keep the client parked until the frontend snapshots and profiling are done.
    output, error = load.communicate("F", timeout=timeout)
    if load.returncode:
        raise RuntimeError(f"load failed: {error}")
    return json.loads(output), before, after, host_before, host_after


def combine_loads(rows, elapsed):
    """Merge per-client histograms at 1 us resolution, weighting every request equally."""
    bins = {}
    for row in rows:
        samples = row.pop("latency_us")
        if not row["validated"] or sum(count for _, count in samples) != row["completed_requests"]:
            raise ValueError("invalid client histogram")
        for value, count in samples:
            bins[value] = bins.get(value, 0) + count
    total = sum(bins.values())
    if not total or len({row["payload_bytes"] for row in rows}) != 1:
        raise ValueError("empty or inconsistent client results")
    ordered = sorted(bins.items())

    def percentile(p):
        rank = int((total - 1) * p)
        for value, count in ordered:
            if rank < count:
                return value
            rank -= count
        raise ValueError("incomplete histogram")

    return {"validated": True, "clients": rows, "connections": sum(row["connections"] for row in rows),
            "completed_requests": total, "elapsed_seconds": elapsed, "requests_per_second": total / elapsed,
            "payload_bytes": rows[0]["payload_bytes"], "client_cpu_seconds": sum(r["client_cpu_seconds"] for r in rows),
            "response_header_bytes": sum(row["header_bytes"] for row in rows) / total,
            "p50_us": percentile(.50), "p95_us": percentile(.95), "p99_us": percentile(.99)}


def measure_cohort(loads, pid, origin_pids, timeout):
    for load in loads:
        wait_load_barrier(load, "READY", timeout)
    host_before = host_snapshot()
    origin_before = [resources(p) for p in origin_pids]
    before = resources(pid)
    start = time.monotonic()
    for load in loads:
        load.stdin.write("G")
        load.stdin.flush()
    for load in loads:
        wait_load_barrier(load, "MEASURED", timeout)
    elapsed = time.monotonic() - start
    after = resources(pid)
    origin_after = [resources(p) for p in origin_pids]
    host_after = host_snapshot()
    clients = []
    for load in loads:
        output, error = load.communicate("F", timeout=timeout)
        if load.returncode:
            raise RuntimeError(f"load failed: {error}")
        clients.append(json.loads(output))
    record = combine_loads(clients, elapsed)
    record["origin_cpu_seconds"] = [resource_delta(a, b, p, 1)["server_cpu_seconds"]
                                    for a, b, p in zip(origin_before, origin_after, origin_pids)]
    return record, before, after, host_before, host_after


def upstream_reuse(requests, connections):
    if len(connections) != 2 or any(not 0 < c <= n for n, c in zip(requests, connections)):
        raise ValueError("invalid origin connection counts")
    return 1 - sum(connections) / sum(requests)


def run_trial(args, backend, scenario, workers, profile=None):
    processes, logs = [], []
    loads = []
    origins, origin_backends, origin_pids = [], [], []
    requested = getattr(args, "baseline_backend", "epoll") if backend == "baseline" else backend
    site = scenario == "proxy_site"
    counted = site or scenario == "proxy_fixed"
    clients = getattr(args, "load_processes", 1)
    rate = getattr(args, "rate", 0)
    detailed = clients > 1 or rate or getattr(args, "detailed", False)
    if backend.startswith(("paced-", "app-")):
        requested = backend.split("-", 1)[1]
    transport = {"frontend": {} if backend in ("nginx", "nginx-stream", "pingora") else {**PACE_TRANSPORT, "PACE_IO_BACKEND": requested},
                 "origin": PACE_TRANSPORT if scenario.startswith("proxy") else None, "load": {}}
    affinity = cpu_affinity(args, workers, transport["origin"] is not None)

    def start(command, directory, settings, cpus):
        log = directory / f"process-{len(logs)}.log"
        logs.append(log)
        with log.open("w") as output:
            p = subprocess.Popen(taskset(command, cpus), stdout=output, stderr=subprocess.STDOUT,
                                 env=process_environment(settings), start_new_session=True)
        processes.append(p)
        return p
    with tempfile.TemporaryDirectory(prefix="pace-gateway-bench-") as temporary:
        directory = Path(temporary)
        (directory / "public").mkdir()
        (directory / "public" / "data.bin").write_bytes(b"x" * args.bytes)
        try:
            if transport["origin"] is not None:
                for index in range(2):
                    upstream = port()
                    p = start([getattr(args, "origin", None) or args.pace, "counted-origin" if counted else "origin", str(upstream), "2", "-", "0", str(args.bytes)], directory,
                              transport["origin"], affinity["origins"][index] if affinity else None)
                    origin_backends.append(wait_worker_backends(p, logs[-1], "epoll", 2))
                    wait_listening(p, upstream)
                    origins.append(upstream)
                    origin_pids.append(p.pid)
            listen = port()
            server_backends = None
            if backend in ("nginx", "nginx-stream"):
                conf = directory / "nginx.conf"
                config = nginx_config(directory, listen, workers, scenario, origins)
                if backend == "nginx-stream":
                    config = config.replace("proxy_buffering on;", "proxy_buffering off;")
                conf.write_text(config)
                p = start([args.nginx, "-p", str(directory), "-c", str(conf)], directory,
                          transport["frontend"], affinity["frontend"] if affinity else None)
                config = conf.read_text()
            elif backend == "pingora":
                p = start([args.pingora, str(listen), str(workers), *map(str, origins), *([] if site else ["0"])], directory,
                          transport["frontend"], affinity["frontend"] if affinity else None)
                config = {"workers": workers, "hosts": ["localhost"] if site else [], "pool": 256, "origins": origins}
            elif backend.startswith("paced-"):
                config = paced_config(listen, workers, origins)
                conf = directory / "pace.toml"
                conf.write_text(config)
                p = start([args.paced, "run", "-c", str(conf)], directory,
                          transport["frontend"], affinity["frontend"] if affinity else None)
            else:
                mode = "proxy-site" if site else ("proxy" if origins else "static")
                resource = ",".join(f"http://127.0.0.1:{n}" for n in origins) if origins else str(directory / "public")
                capacity = 64 * 1024 * 1024 if scenario.endswith("cached") else 0
                p = start([args.baseline if backend == "baseline" else args.pace, mode, str(listen), str(workers), resource, str(capacity), str(args.bytes)], directory,
                          transport["frontend"], affinity["frontend"] if affinity else None)
                if not site:
                    server_backends = wait_worker_backends(p, logs[-1], requested, workers, legacy=backend == "baseline")
                config = {"mode": mode, "workers": workers, "cache_bytes": capacity, "upstreams": 2 if origins else 0}
            wait_listening(p, listen)
            descriptors = None
            if site:
                probe(listen, "unmatched.invalid", "/data.bin", 404)
                if backend.startswith(("paced-", "app-")):
                    descriptors = check_paced_backend(p.pid, requested, workers)
            seconds = getattr(args, "seconds", 0)
            for index in range(clients):
                command = [args.load, str(listen), str(args.connections // clients), str(args.iterations),
                           str(args.warmup), str(args.bytes), "--measurement-barriers"]
                if seconds:
                    command.append(str(seconds))
                if detailed:
                    command.append(str(rate // clients))
                cpus = affinity["load"] if affinity else None
                if cpus and clients > 1:
                    cpus = [cpus[index]]
                loads.append(subprocess.Popen(taskset(command, cpus), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                              stderr=subprocess.PIPE, text=True,
                                              env=process_environment(transport["load"])))
            if detailed:
                record, before, after, host_before, host_after = measure_cohort(loads, p.pid, origin_pids, args.timeout)
            else:
                record, before, after, host_before, host_after = measure_load(loads[0], p.pid, args.timeout, profile)
            completed = record["completed_requests"]
            if (record.get("validated") is not True or completed < args.connections
                    or (seconds and record["elapsed_seconds"] < seconds)
                    or (not seconds and completed != args.connections * args.iterations)):
                raise ValueError("unvalidated/incomplete trial")
            if detailed:
                if (record["connections"] != args.connections or record["payload_bytes"] != args.bytes
                        or any(row["elapsed_seconds"] < seconds for row in record["clients"])
                        or (rate and completed != seconds * rate)):
                    raise ValueError("load differs from requested workload")
                record.update(errors=0, offered_requests_per_second=rate or None)
            if counted:
                counts = [int(probe(origin, "localhost", "/count", 200)) for origin in origins]
                check_origins(counts, completed + args.connections * args.warmup)
                record.update(origin_requests_including_warmup=counts, frontend_descriptors=descriptors)
                if detailed:
                    uses = [int(probe(origin, "localhost", "/connections", 200)) for origin in origins]
                    record.update(origin_connections_including_warmup=uses,
                                  upstream_reuse_including_warmup=upstream_reuse(counts, uses))
            record.update(host_before=host_before, host_after=host_after, backend=backend, scenario=scenario, workers=workers, server_config=config,
                          server_worker_backends=server_backends, origin_worker_backends=origin_backends,
                          transport_environment=transport, cpu_affinity=affinity,
                          **resource_delta(before, after, p.pid, workers + 1 if backend.startswith("nginx") else 1))
            return record
        except Exception:
            for log in logs:
                print(log.read_text()[-4000:], flush=True)
            raise
        finally:
            for load in loads:
                if load.poll() is None:
                    load.kill()
                    load.communicate()
            for p in reversed(processes):
                if p.poll() is None:
                    os.killpg(p.pid, signal.SIGTERM)
                    try: p.wait(timeout=3)
                    except subprocess.TimeoutExpired: os.killpg(p.pid, signal.SIGKILL); p.wait()


def summarize_metric(rows, metric):
    values = [row[metric] for row in rows if row[metric] is not None]
    if not values:
        return None
    return {"median": statistics.median(values), "min": min(values), "max": max(values), "samples": len(values)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("pace", "nginx", "load"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--paced", help="paced executable for proxy_site")
    parser.add_argument("--pingora", help="benchmarks/pingora release executable for proxy_site")
    parser.add_argument("--seconds", type=int, default=0, help="Timed steady state per trial, overrides iterations")
    parser.add_argument("--load-processes", type=int, default=1, help="Concurrent load generators for timed trials")
    parser.add_argument("--rate", type=int, default=0, help="Aggregate scheduled arrivals/s, zero for closed loop")
    parser.add_argument("--detailed", action="store_true", help="Report header size, origin CPU and upstream reuse")
    parser.add_argument("--baseline", help="Optional alternate PACE binary")
    parser.add_argument("--baseline-backend", default="epoll", choices=("epoll", "io_uring"))
    parser.add_argument("--origin", help="Optional PACE binary hosting the proxy origins")
    parser.add_argument("--source", type=Path, default=Path(__file__).resolve().parents[1],
                        help="Source tree used to build --pace (defaults to this script's tree)")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--resume", action="store_true", help="Continue this exact build and workload after interruption")
    parser.add_argument("--connections", type=int, default=32)
    parser.add_argument("--iterations", type=int, default=5000)
    parser.add_argument("--warmup", type=int, default=200)
    parser.add_argument("--bytes", type=int, default=4096)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--workers", default="1,4")
    parser.add_argument("--backends", default="epoll,io_uring,nginx")
    parser.add_argument("--scenarios", default="static,static_cached,proxy,proxy_cached")
    parser.add_argument("--timeout", type=float, default=120)
    add_affinity_arguments(parser)
    args = parser.parse_args()
    source = args.source.resolve(strict=True)
    if platform.system() != "Linux": parser.error("performance measurements are Linux-only")
    if not (1 <= args.connections <= 4096 and 1 <= args.iterations <= 1000000 and 0 <= args.warmup <= 100000 and
            1 <= args.bytes <= 16*1024*1024 and 1 <= args.repeats <= 100 and args.timeout > 0): parser.error("invalid workload")
    backends = args.backends.split(","); workers = list(map(int, args.workers.split(","))); scenarios = args.scenarios.split(",")
    site_backends = {"paced-epoll", "paced-io_uring", "app-epoll", "app-io_uring", "pingora", "nginx", "nginx-stream"}
    if not 0 <= args.seconds <= 600 or args.seconds >= args.timeout:
        parser.error("seconds must be 0-600 and below timeout")
    if not all(1 <= n <= 64 for n in workers):
        parser.error("invalid worker count")
    if not 1 <= args.load_processes <= 64 or args.connections % args.load_processes:
        parser.error("connections must divide evenly over 1-64 load processes")
    if not 0 <= args.rate <= 1000000 or args.rate % args.load_processes:
        parser.error("rate must divide evenly over the clients and be in 0-1000000")
    if args.load_cpus and len(args.load_cpus) < args.load_processes:
        parser.error("each load process needs a separate CPU")
    if (args.load_processes > 1 or args.rate or args.detailed) and not args.seconds:
        parser.error("multiple clients, rate and detailed counters require --seconds")
    if scenarios in (["proxy_site"], ["proxy_fixed"]):
        allowed = site_backends if scenarios == ["proxy_site"] else {"epoll", "io_uring", "nginx", "nginx-stream", "pingora"}
        if not set(backends) <= allowed:
            parser.error(f"{scenarios[0]} supports {sorted(allowed)}")
        if "pingora" in backends and not args.pingora:
            parser.error("pingora backend requires --pingora")
        if any(b.startswith("paced-") for b in backends) and not args.paced:
            parser.error("paced backend requires --paced")
    elif (not set(backends) <= {"epoll", "io_uring", "nginx", "baseline"} or
          not set(scenarios) <= {"static", "static_cached", "proxy", "proxy_cached"}):
        parser.error("use proxy_site separately from the classic matrix")
    if "baseline" in backends and not args.baseline: parser.error("baseline backend requires --baseline")
    try:
        cpu_affinity(args, max(workers), any(s.startswith("proxy") for s in scenarios))
    except ValueError as error:
        parser.error(str(error))
    for name in ("paced", "pingora"):
        if getattr(args, name):
            setattr(args, name, str(Path(getattr(args, name)).resolve(strict=True)))
    if args.baseline: args.baseline = str(Path(args.baseline).resolve(strict=True))
    if args.origin: args.origin = str(Path(args.origin).resolve(strict=True))
    for name in ("pace", "nginx", "load"):
        setattr(args, name, str(Path(getattr(args, name)).resolve(strict=True)))
    result = {"schema": 3, "environment": {"platform": platform.platform(), "cpu": platform.processor(),
               "cpuinfo": Path("/proc/cpuinfo").read_text(), "nginx": subprocess.check_output([args.nginx, "-V"], stderr=subprocess.STDOUT, text=True),
               "source_commit": source_revision(source),
               "compiler": subprocess.check_output(["c++", "--version"], text=True),
               "source_sha256": source_hashes(source),
               "runner_sha256": digest(__file__),
               "binary_sha256": {name: digest(getattr(args, name)) for name in ("pace", "nginx", "load", "baseline", "origin", "paced", "pingora") if getattr(args, name)}},
              "workload": {key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()}, "trials": []}
    result["workload"].pop("resume")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.resume and args.output.exists():
        previous = json.loads(args.output.read_text())
        if any(previous.get(key) != result[key] for key in ("schema", "environment", "workload")):
            parser.error("cannot resume a different workload or build")
        result["trials"] = previous["trials"]

    def save():
        with tempfile.NamedTemporaryFile(dir=args.output.parent, mode="w", delete=False) as handle:
            json.dump(result, handle, indent=2)
            handle.write("\n")
        Path(handle.name).replace(args.output)

    index = 0
    for scenario in scenarios:
        for worker_count in workers:
            for repeat in range(args.repeats):
                order = backends[repeat % len(backends):] + backends[:repeat % len(backends)]
                for backend in order:
                    index += 1
                    if index <= len(result["trials"]):
                        existing = result["trials"][index - 1]
                        if (not existing.get("validated") or
                                (existing["scenario"], existing["workers"], existing["backend"], existing["trial"])
                                != (scenario, worker_count, backend, repeat + 1)):
                            parser.error("resume file has invalid trials or different rotation")
                        continue
                    record = run_trial(args, backend, scenario, worker_count)
                    record["trial"] = repeat + 1
                    result["trials"].append(record)
                    save()
                    print(f'{scenario} workers={worker_count} {backend} trial={repeat+1}: {record["requests_per_second"]:.0f} req/s, p99={record["p99_us"]:.1f} us', flush=True)
    if index != len(result["trials"]):
        parser.error("resume file has unexpected trials")
    summaries = []
    for scenario in scenarios:
        for worker_count in workers:
            for backend in backends:
                rows = [r for r in result["trials"] if (r["scenario"], r["workers"], r["backend"]) == (scenario, worker_count, backend)]
                summaries.append({"scenario": scenario, "workers": worker_count, "backend": backend,
                                  **{metric: summarize_metric(rows, metric)
                                     for metric in ("requests_per_second", "p50_us", "p95_us", "p99_us", "server_cpu_seconds", "server_process_high_water_rss_bytes")}})
    result["summaries"] = summaries
    save()

if __name__ == "__main__":
    main()
