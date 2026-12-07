#!/usr/bin/env python3
"""Run isolated loopback trials on Linux inside nas.sh bench."""
import argparse
import collections
import contextlib
import csv
import hashlib
import itertools
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import statistics
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
PEER = Path("build/external/linux/x86_64/releasedbg/pace_external_peer")
# The same adapter and flags with --crypto=aws-lc. Only the TLS suite measures it.
PEER_AWS = Path("build/external-aws/linux/x86_64/releasedbg/pace_external_peer")
TLS_CLIENT = Path("build/external/tls_client")
H2O = Path("peers/h2o/build/h2o")
MSQUIC = Path("peers/msquic/build/bin/Release/secnetperf")
NGTCP2 = Path("peers/ngtcp2/build/examples")
NGTCP2_H3 = NGTCP2 / "osslserver"
NGTCP2_PERF = NGTCP2 / "osslperfserver"
QUICHE_BIN = Path("peers/quiche/target/release")
QUICHE_SERVER = QUICHE_BIN / "quiche-server"
RUST = Path("build/rust/release/comparison-server")
GO = Path("build/external/go-peer")
ECHO_CLIENT = Path("build/external/echo-client")
CIPHER = "TLS_AES_128_GCM_SHA256"
TLS_PEERS = ("pace", "pace-aws", "openssl", "rustls")
CLOCK_TICKS = os.sysconf("SC_CLK_TCK")
PERCENTILES = (50, 95, 99)


def cpu_list(value):
    cpus = set()
    for item in value.split(","):
        first, _, last = item.partition("-")
        cpus.update(range(int(first), int(last or first) + 1))
    return cpus


def pinned(cpus, *command):
    return ["taskset", "-c", cpus, *map(str, command)]


def checked(command, cwd=ROOT, **kwargs):
    return subprocess.run(command, cwd=cwd, check=True, capture_output=True, text=True, timeout=75, **kwargs)


def process_ticks(pid):
    """Count user and system ticks for all live processes in the server group."""
    total = 0
    for path in Path("/proc").glob("[0-9]*/stat"):
        try:
            fields = path.read_text().rsplit(") ", 1)[1].split()
        except (FileNotFoundError, ProcessLookupError, PermissionError):
            continue
        if int(fields[2]) == pid:
            total += int(fields[11]) + int(fields[12])
    return total


def listening(port, udp):
    tables = ("udp", "udp6") if udp else ("tcp",)
    for name in tables:
        for row in Path("/proc/net", name).read_text().splitlines()[1:]:
            _, local, _, state, *_ = row.split()
            if local.endswith(f":{port:04X}") and state == ("07" if udp else "0A"):
                return True
    return False


@contextlib.contextmanager
def server(command, path, port, udp=False):
    if listening(port, udp):
        raise RuntimeError(f"port {port} is already in use")
    with path.open("w") as log:
        child = subprocess.Popen(command, cwd=ROOT, start_new_session=True, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 6
            while not listening(port, udp):
                if child.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f"server did not listen: {path}")
                time.sleep(0.02)
            if child.poll() is not None:
                raise RuntimeError(f"server exited: {path}")
            yield child
        finally:
            with contextlib.suppress(ProcessLookupError):
                os.killpg(child.pid, signal.SIGTERM)
            try:
                child.wait(5)
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                child.wait()


def values(histogram):
    total = sum(histogram.values())
    if not total:
        raise ValueError("empty latency histogram")
    result = {"requests": total}
    percentiles = iter(PERCENTILES)
    percentile = next(percentiles, None)
    cumulative = 0
    for us, count in sorted(histogram.items()):
        cumulative += count
        while percentile and cumulative >= math.ceil(total * percentile / 100):
            result[f"p{percentile}_us"] = us
            percentile = next(percentiles, None)
    return result


def parse_wrk(output):
    requests, duration, *errors = map(int, re.search(r"^counts ([\d ]+)$", output, re.M)[1].split())
    if not requests or not duration or any(errors):
        raise ValueError(f"bad wrk counters: {requests}, {duration}, {errors}")
    p50, p95, p99 = map(float, re.search(r"^latency_us ([\d. ]+)$", output, re.M)[1].split())
    return {
        "requests": requests,
        "requests_per_s": requests * 1_000_000 / duration,
        "p50_us": p50,
        "p95_us": p95,
        "p99_us": p99,
    }


def parse_h2load(output, log):
    summary = re.search(r"finished in \S+, ([\d.]+) req/s", output)
    counts = re.search(
        r"requests: \d+ total, \d+ started, \d+ done, (\d+) succeeded, (\d+) failed, (\d+) errored, (\d+) timeout",
        output,
    )
    if not summary or not counts or not re.search(r"^Application protocol: h2c?$", output, re.M):
        raise ValueError("h2load did not report HTTP/2 results")
    succeeded, failed, errored, timeout = map(int, counts.groups())
    if not succeeded or any((failed, errored, timeout)):
        raise ValueError(f"h2load reported failures: {counts[0]}")
    histogram = collections.Counter()
    with log.open() as source:
        for row in source:
            _, status, us, *_ = row.split()
            if status != "200":
                raise ValueError(f"h2load got HTTP status {status}")
            histogram[int(us)] += 1
    results = values(histogram)
    if results["requests"] != succeeded:
        raise ValueError(f"h2load latency log count differs from summary: {results['requests']} vs {succeeded}")
    return dict(results, requests_per_s=float(summary[1])), histogram


def http_config(impl, mode, workers, port, scratch, cert, key):
    root = scratch / "www"
    cert_args = [cert, key] if mode.endswith("-tls") or mode == "h3" else []
    if impl == "pace":
        return [PEER, mode, port, workers, *cert_args], None
    if impl in ("hyper", "go"):
        return [RUST if impl == "hyper" else GO, mode, port, workers, *cert_args], None
    if impl == "ngtcp2":
        return ngtcp2_server(NGTCP2_H3, port, cert, key, "--htdocs", root), None
    if impl == "quiche":
        return quiche_server(port, cert, key, "HTTP/3", "--root", root), None
    if impl == "nginx":
        listen = f"127.0.0.1:{port}"
        if mode == "h3":
            listen += " quic reuseport"
        else:
            if cert_args:
                listen += " ssl"
            if workers > 1:
                listen += " reuseport"
        tls = (
            f"ssl_certificate {cert}; ssl_certificate_key {key}; ssl_protocols TLSv1.3; "
            f"ssl_conf_command Ciphersuites {CIPHER}; ssl_ecdh_curve X25519; ssl_session_tickets off;"
            if cert_args else ""
        )
        h2 = "http2 on; http2_max_concurrent_streams 100;" if mode.startswith("h2") else ""
        h3 = "quic_gso on;" if mode == "h3" else ""
        text = f"""worker_processes {workers};
daemon off;
pid {scratch}/nginx.pid;
error_log stderr warn;
events {{ worker_connections 4096; }}
http {{
    access_log off;
    client_body_temp_path {scratch}/client-body;
    proxy_temp_path {scratch}/proxy;
    fastcgi_temp_path {scratch}/fastcgi;
    uwsgi_temp_path {scratch}/uwsgi;
    scgi_temp_path {scratch}/scgi;
    sendfile on;
    tcp_nodelay on;
    open_file_cache max=32 inactive=1h;
    keepalive_requests 10000000;
    keepalive_timeout 75s;
    server {{
        listen {listen};
        server_name localhost;
        root {root};
        default_type application/octet-stream;
        {h2}
        {h3}
        {tls}
    }}
}}
"""
        path = scratch / "nginx.conf"
        path.write_text(text)
        return ["/usr/sbin/nginx", "-p", scratch, "-c", path], text
    ssl = f"""  ssl:
    certificate-file: {cert}
    key-file: {key}
    minimum-version: TLSv1.3
    maximum-version: TLSv1.3
    cipher-suite-tls1.3: [{CIPHER}]
    key-exchange-tls1.3: [x25519]
    ocsp-update-interval: 0
""" if cert_args else ""
    listener_type = "  type: quic\n" if mode == "h3" else ""
    h3_global = "http3-gso: ON\n" if mode == "h3" else ""
    text = f"""num-threads: {workers}
tcp-reuseport: {'ON' if workers > 1 else 'OFF'}
max-connections: 4096
http2-max-concurrent-requests-per-connection: 100
{h3_global}listen:
  host: 127.0.0.1
  port: {port}
{listener_type}{ssl}hosts:
  "localhost":
    paths:
      "/":
        file.dir: {root}
"""
    path = scratch / "h2o.conf"
    path.write_text(text)
    return [H2O, "-c", path], text


@contextlib.contextmanager
def profile(pid, scratch, raw, enabled):
    if not enabled:
        yield
        return
    data = scratch / "perf.data"
    data.unlink(missing_ok=True)
    command = ["perf", "record", "--no-buildid-cache", "-e", "cpu-clock", "-F", "99", "--call-graph", "dwarf,8192",
               "-p", str(pid), "-o", str(data)]
    raw.with_suffix(".perf-command").write_text(
        shlex.join(command).replace(str(scratch), "$RUN").replace(str(pid), "$SERVER_PID") + "\n"
    )
    log_path = raw.with_suffix(".perf-log")
    with log_path.open("w") as log:
        recorder = subprocess.Popen(command, cwd=ROOT, stdout=log, stderr=log)
        try:
            time.sleep(0.15)
            yield
        finally:
            if recorder.poll() is None:
                recorder.send_signal(signal.SIGINT)
            recorder.wait(10)
    log_path.write_text(log_path.read_text().replace(str(scratch), "$RUN").replace(str(ROOT), "$SOURCE"))
    if recorder.returncode not in (0, -signal.SIGINT, 128 + signal.SIGINT) or not data.exists():
        raise RuntimeError(f"perf record exited {recorder.returncode}; see perf-log")
    report = checked(["perf", "report", "-i", str(data), "--stdio", "--no-children", "-g", "none",
                      "--sort", "dso,symbol", "--percent-limit", "0.5"])
    portable = report.stdout.replace(str(ROOT) + "/", "$SOURCE/")
    raw.with_suffix(".perf-report").write_text("\n".join(line.rstrip() for line in portable.splitlines()) + "\n")


def run_http(args, impl, case, scratch, raw, certs):
    mode, workers, size = case
    cert, key = certs["ecdsa"]
    command, config = http_config(impl, mode, workers, args.port, scratch, cert, key)
    if config:
        portable = config.replace(str(scratch), "$RUN")
        raw.with_name(impl + ".conf").write_text("\n".join(line.rstrip() for line in portable.splitlines()) + "\n")
    tls = mode.endswith("-tls") or mode == "h3"
    protocol = mode.split("-")[0]
    url = f"{'https' if tls else 'http'}://127.0.0.1:{args.port}/{size}.bin"
    client_cpus = args.client_cpus
    load_threads = min(4, len(cpu_list(client_cpus)))
    connections = 32 if workers == 1 else 64
    if protocol == "h1":
        load = pinned(
            client_cpus, "wrk", "-t", load_threads, "-c", connections, "-d", f"{args.seconds}s",
            "--latency", "-s", HERE / "wrk.lua", url,
        )
    elif protocol == "h2":
        load = pinned(
            client_cpus, "h2load", "-t", load_threads, "-c", connections, "-m", "8",
            "-D", f"{args.seconds}s", "-N", "4s", "--alpn-list=h2", "--tls13-ciphers", CIPHER,
            "--groups=X25519", "--log-file", scratch / "requests.tsv", url,
        )
    else:
        load = pinned(client_cpus, PEER, "h3-load", args.port, size, args.seconds, 8, load_threads, 8, cert)

    curl_mode = {
        "h1": "--http1.1",
        "h2": "--http2" if tls else "--http2-prior-knowledge",
        "h3": "--http3-only",
    }[protocol]
    probe = pinned(
        client_cpus, "curl", "-fsS", "--max-time", "5", "--resolve",
        f"localhost:{args.port}:127.0.0.1", curl_mode, "--cacert", cert,
        *(("--retry", "2", "--retry-max-time", "10") if protocol == "h3" else ()),
        "-w", "%{http_version}", "-o", scratch / "body", url.replace("127.0.0.1", "localhost"),
    )
    cpus = args.server_cpus if workers > 1 else args.single_cpu
    command = pinned(cpus, *command)
    record_commands(raw, scratch, command, probe, load)
    with server(command, raw.with_suffix(".server"), args.port, protocol == "h3") as child:
        for _ in range(3):
            version = save_command_output(probe, raw.with_name(impl + "-probe"))
            if version != {"h1": "1.1", "h2": "2", "h3": "3"}[protocol]:
                raise ValueError(f"wrong negotiated HTTP version {version}")
            if (scratch / "body").read_bytes() != b"x" * size:
                raise ValueError("unexpected HTTP payload")
        (scratch / "requests.tsv").unlink(missing_ok=True)
        with profile(child.pid, scratch, raw, args.profile == impl):
            ticks = process_ticks(child.pid)
            output = save_command_output(load, raw)
            used = process_ticks(child.pid) - ticks
        if child.poll() is not None or used < 0:
            raise RuntimeError("server process changed during measurement")
    if protocol == "h1":
        result = parse_wrk(output)
    elif protocol == "h2":
        result, histogram = parse_h2load(output, scratch / "requests.tsv")
        raw.with_suffix(".latency.csv").write_text(
            "microseconds,count\n" + "".join(f"{us},{n}\n" for us, n in sorted(histogram.items()))
        )
    else:
        histogram = {int(us): int(count) for us, count in (row.split(",") for row in output.splitlines())}
        result = values(histogram)
        result["requests_per_s"] = result["requests"] / args.seconds
    return dict(result, server_cpu_us=used / CLOCK_TICKS / result["requests"] * 1_000_000, cpu_ticks=used)


def run_tls(args, impl, case, scratch, raw, certs):
    version, group, cert_type, mode = case
    cert, key = certs[cert_type]
    cipher12 = f"ECDHE-{'ECDSA' if cert_type == 'ecdsa' else 'RSA'}-AES128-GCM-SHA256"
    if impl in ("pace", "pace-aws"):
        command = [PEER if impl == "pace" else PEER_AWS, "tls", args.port, 1, cert, key, version, group, mode]
    elif impl == "rustls":
        command = [RUST, "tls", args.port, 1, cert, key, version, group, mode]
    else:
        server_groups = "X25519:P-256" if (version, group, cert_type) == ("12", "X25519", "ecdsa") else group
        command = [
            "openssl", "s_server", "-accept", f"127.0.0.1:{args.port}", "-quiet",
            f"-tls1_{version[-1]}", "-cert", cert, "-key", key, "-groups", server_groups,
            "-cipher", cipher12, "-ciphersuites", CIPHER, "-no_cache",
            "-num_tickets", 1 if mode == "resumed" else 0,
        ]
        if version == "12":
            command += ["-no_ticket"]

    command = pinned(args.single_cpu, *command)
    load = pinned(args.latency_cpu, TLS_CLIENT, args.port, cert, version, group, mode, cert_type, args.handshakes)
    record_commands(raw, scratch, command, load)
    with server(command, raw.with_suffix(".server"), args.port) as child:
        with profile(child.pid, scratch, raw, args.profile == impl):
            output = save_command_output(load, raw)
    header, *samples = output.splitlines()
    samples = list(map(int, samples))
    if header != "nanoseconds" or len(samples) != args.handshakes or min(samples) <= 0:
        raise ValueError("incomplete TLS measurements")
    return {"handshakes_per_s": len(samples) * 1e9 / sum(samples), "handshakes": len(samples)}


def ngtcp2_server(binary, port, cert, key, *options):
    return [binary, "--quiet", "--ciphers", CIPHER, "--groups", "X25519", *options,
            "127.0.0.1", port, key, cert]


def quiche_server(port, cert, key, protocol, *options):
    return [QUICHE_SERVER, "--listen", f"127.0.0.1:{port}", "--cert", cert, "--key", key,
            "--no-retry", "--http-version", protocol, *options]


def quic_config(impl, port, cpu, cert, key):
    if impl == "quinn":
        return [RUST, "quic", port, 1, cert, key]
    if impl == "pace":
        return [PEER, "quic", port, 1, cert, key]
    if impl == "ngtcp2":
        return ngtcp2_server(
            NGTCP2_PERF, port, cert, key, "--cc=cubic", "--max-data=4194304",
            "--max-stream-data-bidi-local=262144", "--max-stream-data-bidi-remote=262144",
            "--max-stream-data-uni=262144",
        )
    if impl == "quiche":
        return quiche_server(port, cert, key, "perf", "--cc-algorithm=cubic",
                             "--max-data=4194304", "--max-stream-data=262144")
    return [
        MSQUIC, f"-bind:127.0.0.1:{port}", f"-cert:{cert}", f"-key:{key}",
        f"-cpu:{cpu}", "-cc:cubic", "-ecn:0", "-cipher:1",
    ]


def run_quic(args, impl, case, scratch, raw, certs):
    cert, key = certs["ecdsa"]
    command = quic_config(impl, args.port, args.single_cpu, cert, key)
    load = [
        MSQUIC, "-target:127.0.0.1", f"-port:{args.port}", f"-cpu:{args.latency_cpu}", "-cc:cubic",
        "-ecn:0", "-cipher:1", "-threads:1", "-conns:1", "-streams:1", "-rconn:0",
    ]
    if case == ("bulk",):
        load += ["-up:8", "-down:67108864", "-iosize:65536", "-ptput:1", "-pctput:1"]
    else:
        load += ["-up:64", "-down:64", "-rstream:1", f"-run:{args.seconds}s", "-platency:1"]
    command = pinned(args.single_cpu, *command)
    load = pinned(args.latency_cpu, *load)
    record_commands(raw, scratch, command, load)
    profiling = args.profile == impl
    with server(command, raw.with_suffix(".server"), args.port, udp=True) as child:
        with profile(child.pid, scratch, raw, profiling):
            output = save_command_output(load, raw)
            result = parse_quic(output, case)
            if profiling and case == ("bulk",):
                for repeat in range(2, 9):
                    sample = save_command_output(load, raw.with_name(f"{raw.name}-{repeat}"))
                    parse_quic(sample, case)
    return result


def parse_quic(output, case):
    if case == ("bulk",):
        match = re.search(r"Result: Download 67108864 bytes @ \d+ kbps \(([\d.]+) ms\)", output)
        if not match:
            raise ValueError("incomplete QUIC download")
        return {"mib_per_s": 64000 / float(match[1]), "bytes": 67108864}
    match = re.search(r"Result: (\d+) RPS, Latency,us .*?50th: (\d+), .*?99th: (\d+),", output)
    if not match:
        raise ValueError("missing QUIC latency statistics")
    rps, p50, p99 = map(float, match.groups())
    return {"requests_per_s": rps, "p50_us": p50, "p99_us": p99}


def parse_echo(output, expected):
    row = json.loads(output)
    if not isinstance(row, dict):
        raise ValueError("invalid echo record")
    if row.get("validated") is not True or type(row.get("requests")) is not int or row["requests"] != expected:
        raise ValueError("incomplete or invalid echo")
    seconds, p50, p99 = (row.get(key) for key in ("seconds", "p50_us", "p99_us"))
    if not all(type(x) in (float, int) and math.isfinite(x) and x > 0 for x in (seconds, p50, p99)) or p50 > p99:
        raise ValueError("invalid echo timing")
    return {"requests": expected, "requests_per_s": expected / seconds, "p50_us": p50, "p99_us": p99}


def run_echo(args, impl, case, scratch, raw, certs):
    mode, connections, size = case
    if impl in ("go", "gorilla", "tokio", "tungstenite"):
        command = [GO if impl in ("go", "gorilla") else RUST, mode, args.port, 1]
    elif mode == "tcp":
        command = [PEER.with_name("pace_bench"), "--backend", impl, "--serve-port", args.port]
    elif impl == "pace":
        command = [PEER, "ws", args.port, 1]
    elif impl == "ws":
        command = ["node", HERE / "node/server.js", args.port]
    else:
        command = [Path("build/external") / impl, args.port]
    command = pinned(args.single_cpu, *command)
    client = pinned(args.client_cpus if connections > 1 else args.latency_cpu,
                    ECHO_CLIENT, mode, args.port, connections, size)
    probe, load = [*client, "0", "1"], [*client, "500", "5000"]
    record_commands(raw, scratch, command, probe, load)
    with server(command, raw.with_suffix(".server"), args.port) as child:
        parse_echo(save_command_output(probe, raw.with_name(impl + "-probe")), connections)
        result = parse_echo(save_command_output(load, raw), connections * 5000)
        if child.poll() is not None:
            raise RuntimeError("echo server exited")
    return result


def record_commands(raw, scratch, *commands):
    raw.with_name(raw.name.split("-", 1)[1] + ".commands").write_text(
        "".join(shlex.join(list(map(str, command))).replace(str(scratch), "$RUN").replace(str(ROOT) + "/", "")
                + "\n" for command in commands)
    )


def save_command_output(command, raw):
    try:
        result = checked(command)
    except subprocess.CalledProcessError as failure:
        raw.with_suffix(".out").write_text(failure.stdout)
        raw.with_suffix(".err").write_text(failure.stderr)
        raise
    raw.with_suffix(".out").write_text(result.stdout)
    if result.stderr:
        raw.with_suffix(".err").write_text(result.stderr)
    return result.stdout


def make_fixtures(scratch, manifest):
    www = scratch / "www"
    www.mkdir()
    for size in (64, 4096):
        (www / f"{size}.bin").write_bytes(b"x" * size)
    certs = {}
    for cert_type, spec in (("ecdsa", "ec"), ("rsa", "rsa:2048")):
        cert = Path("cert-" + cert_type + ".pem")
        key = Path("key-" + cert_type + ".pem")
        command = [
            "openssl", "req", "-new", "-x509", "-nodes", "-newkey", spec, "-sha256", "-days", "7",
            "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
            "-keyout", str(key), "-out", str(cert),
        ]
        if spec == "ec":
            command += ["-pkeyopt", "ec_paramgen_curve:P-256"]
        checked(command, cwd=scratch)
        certs[cert_type] = scratch / cert, scratch / key
        manifest[cert_type] = {
            "command": command,
            "certificate": checked(["openssl", "x509", "-in", cert, "-noout", "-fingerprint", "-sha256"],
                                   cwd=scratch).stdout.strip(),
        }
    return certs


def rotation(peers, repeat):
    offset = repeat % len(peers)
    order = list(peers)
    if repeat // len(peers) % 2:
        order.reverse()
    return order[offset:] + order[:offset]


def close_results(rows, metric):
    rates = collections.defaultdict(list)
    for row in rows:
        rates[row["peer"]].append(row[metric])
    for a, b in itertools.combinations(rates.values(), 2):
        m1, m2 = sorted((statistics.median(a), statistics.median(b)))
        if m1 >= 0.95 * m2 or max(min(a), min(b)) <= min(max(a), max(b)):
            return True
    return False


def cases_for(suite):
    if suite == "tcp":
        return [("tcp", 8, 64)]
    if suite == "ws":
        return [("ws", 1, 64), ("ws", 8, 64), ("ws", 1, 16384)]
    if suite == "http":
        return list(itertools.product(("h1", "h1-tls", "h2", "h2-tls"), (1, 4), (64, 4096)))
    if suite == "h3":
        return [("h3", 1, size) for size in (64, 4096)]
    if suite == "tls":
        return [(version, group, cert, mode) for version, group, cert, mode in
                itertools.product(("13", "12"), ("X25519", "P-256"), ("ecdsa", "rsa"), ("full", "resumed"))
                if version == "13" or mode == "full"]
    return [("bulk",), ("latency",)]


def summarize(rows):
    groups = collections.defaultdict(list)
    for row in rows:
        if "error" not in row:
            groups[tuple(row["case"]), row["peer"]].append(row)
    for (case, peer), entries in groups.items():
        metrics = {}
        for key, value in entries[0].items():
            if (key.endswith(("_us", "_per_s")) and isinstance(value, (float, int))):
                numbers = [row[key] for row in entries]
                metrics[key] = [statistics.median(numbers), min(numbers), max(numbers)]
        yield {"case": case, "peer": peer, "trials": len(entries), **metrics}


def save_summary(output, rows):
    summary = list(summarize(rows))
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    with (output / "summary.csv").open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(("case", "peer", "trials", "metric", "median", "min", "max"))
        for entry in summary:
            case = "-".join(map(str, entry["case"]))
            for key, bounds in entry.items():
                if key not in ("case", "peer", "trials"):
                    writer.writerow((case, entry["peer"], entry["trials"], key, *bounds))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=("http", "h3", "tls", "quic", "tcp", "ws"))
    parser.add_argument("output", type=Path)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--seconds", type=int, default=2)
    parser.add_argument("--handshakes", type=int, default=1000)
    parser.add_argument("--port", type=int, default=38443)
    parser.add_argument("--server-cpus", default="4-7")
    parser.add_argument("--single-cpu", default="4")
    parser.add_argument("--client-cpus", default="8-15")
    parser.add_argument("--latency-cpu", default="8")
    parser.add_argument("--case", help="run one case, e.g. h2-tls-4-4096, or 13-P-256-ecdsa-resumed")
    parser.add_argument("--http-mode", choices=("h1", "h1-tls", "h2", "h2-tls"), help="measure one block under the host lock")
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument(
        "--profile", choices=("pace", "pace-aws", "h2o", "nginx", "msquic", "ngtcp2", "quiche", "openssl"),
        help="profile one server in a separate run",
    )
    args = parser.parse_args()
    server_cpus = cpu_list(args.server_cpus)
    client_cpus = cpu_list(args.client_cpus)
    if (len(server_cpus) != 4 or len(cpu_list(args.single_cpu)) != 1 or len(cpu_list(args.latency_cpu)) != 1
            or not cpu_list(args.single_cpu) <= server_cpus or not cpu_list(args.latency_cpu) <= client_cpus
            or server_cpus & client_cpus or not client_cpus or not (server_cpus | client_cpus) <= os.sched_getaffinity(0)):
        parser.error("use disjoint, available server and load CPU sets and valid one-CPU subsets")
    if not args.seconds > 0 or not args.handshakes > 0:
        parser.error("seconds and handshakes must be positive")
    cases = cases_for(args.suite)
    if args.http_mode and args.suite != "http":
        parser.error("--http-mode requires the HTTP suite")
    if args.case:
        cases = [case for case in cases if "-".join(map(str, case)) == args.case]
        if not cases:
            parser.error("unknown case")

    if args.suite == "http":
        execute, peers, metric = run_http, ("pace", "nginx", "h2o", "hyper", "go"), "requests_per_s"
    elif args.suite == "h3":
        execute, peers, metric = run_http, ("pace", "nginx", "h2o", "ngtcp2", "quiche"), "requests_per_s"
    elif args.suite == "tls":
        execute, peers, metric = run_tls, TLS_PEERS, "handshakes_per_s"
    elif args.suite == "tcp":
        execute, peers, metric = run_echo, ("pace", "asio", "libuv", "tokio", "go"), "requests_per_s"
    elif args.suite == "ws":
        execute, peers, metric = run_echo, ("pace", "uws", "beast", "tungstenite", "gorilla", "ws"), "requests_per_s"
    else:
        execute, peers, metric = run_quic, ("pace", "msquic", "ngtcp2", "quiche", "quinn"), "requests_per_s"
    if args.profile:
        if args.profile not in peers or not args.case:
            parser.error("profiling requires one case and a peer in its suite")
        peers = (args.profile,)
        args.smoke = True
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=bool(args.http_mode))
    manifest_name = f"manifest-{args.http_mode}.json" if args.http_mode else "manifest.json"
    if (args.output / manifest_name).exists():
        parser.error("output already contains this measurement")
    manifest = {"options": {k: str(v) if isinstance(v, Path) else v for k, v in vars(args).items()},
                "cpu_ticks_per_second": CLOCK_TICKS, "loadavg": Path("/proc/loadavg").read_text().strip()}
    manifest["options"]["output"] = args.output.name
    versions = (["uname", "-srmo"], ["lscpu"], ["gcc-14", "--version"], ["openssl", "version", "-a"],
                ["/usr/sbin/nginx", "-V"], ["wrk", "--version"], ["h2load", "--version"], [str(H2O), "--version"])
    for command in versions:
        if shutil.which(command[0], path=str(ROOT) + ":/usr/sbin:/usr/bin:/bin") or (ROOT / command[0]).exists():
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=10)
            manifest[command[0]] = (result.stdout + result.stderr).strip()
    manifest["sha256"] = {}
    for binary in (PEER, PEER_AWS, TLS_CLIENT, H2O, MSQUIC, NGTCP2_H3, NGTCP2_PERF, QUICHE_SERVER, RUST, GO, ECHO_CLIENT,
                   PEER.with_name("pace_bench"), Path("build/external/uws"), Path("build/external/beast")):
        if (ROOT / binary).is_file():
            with (ROOT / binary).open("rb") as executable:
                manifest["sha256"][str(binary)] = hashlib.file_digest(executable, "sha256").hexdigest()
    ledger_path = args.output / "trials.jsonl"
    rows = [json.loads(line) for line in ledger_path.read_text().splitlines()] if args.http_mode and ledger_path.exists() else []
    first_row = len(rows)
    with tempfile.TemporaryDirectory(prefix="run-", dir=args.output.parent) as tmp:
        scratch = Path(tmp)
        certs = make_fixtures(scratch, manifest)
        (args.output / manifest_name).write_text(json.dumps(manifest, indent=2) + "\n")
        with ledger_path.open("a") as ledger:
            for index, case in enumerate(cases):
                if args.http_mode and case[0] != args.http_mode:
                    continue
                label = "-".join(map(str, case))
                current = []
                case_dir = args.output / label
                case_dir.mkdir()
                for trial in range(1 if args.smoke else 9):
                    if trial == 5 and not args.case:
                        relevant = "mib_per_s" if case == ("bulk",) else metric
                        valid = [row for row in current if "error" not in row]
                        if len(valid) == len(peers) * 5 and not close_results(valid, relevant):
                            break
                    for peer in rotation(peers, trial + index):
                        raw = case_dir / f"{trial + 1}-{peer}"
                        row = {"case": case, "trial": trial + 1, "peer": peer}
                        try:
                            row.update(execute(args, peer, case, scratch, raw, certs))
                        except (ValueError, OSError, RuntimeError, TypeError, subprocess.SubprocessError) as failure:
                            row["error"] = str(failure).replace(str(scratch), "$RUN").replace(str(ROOT) + "/", "")
                        print(json.dumps(row), flush=True)
                        ledger.write(json.dumps(row) + "\n")
                        ledger.flush()
                        current.append(row)
                rows.extend(current)
                save_summary(args.output, rows)
    return int(any("error" in row for row in rows[first_row:]))


if __name__ == "__main__":
    raise SystemExit(main())
