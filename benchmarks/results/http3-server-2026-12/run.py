#!/usr/bin/env python3
"""Rotate HTTP/3 servers using the original comparison's common client and fixture."""
import argparse
import contextlib
import gzip
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import signal
import struct
import subprocess
import tempfile
import time

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("external", HERE.parent / "external-2026-12/run.py")
external = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(external)
ORIGINAL_CONFIG = external.http_config
RELEASE = Path("../p9-9-v061/build/release/linux/x86_64/releasedbg/pace_release_h3")
CASE = ("h3", 1, 4096)
CALLS = ("recvfrom", "recvmsg", "recvmmsg", "sendto", "sendmsg", "sendmmsg", "epoll_wait",
         "epoll_ctl", "timerfd_settime", "rx_messages", "rx_datagrams", "rx_gro", "rx_bytes",
         "tx_messages", "tx_datagrams", "tx_gso", "tx_bytes", "rx_gro_datagrams", "tx_gso_datagrams",
         "rx_max_datagram", "tx_max_datagram", "tx_datagrams_over_1472")


def portable(output, scratch):
    return output.replace(str(scratch), "$RUN").replace(str(external.ROOT.parent), "$NAS")


@contextlib.contextmanager
def trace(mode, root_pid, scratch, raw):
    children = Path(f"/proc/{root_pid}/task/{root_pid}/children").read_text().split()
    # nginx forks a worker which owns the UDP socket and processes requests.
    pid = children[0] if raw.name.endswith("-nginx") else str(root_pid)
    data = scratch / "perf.data"
    stat = raw.with_suffix(".stat")
    if mode == "record":
        command = ["perf", "record", "--no-buildid-cache", "-e", "cycles", "-F", "997", "-g",
                   "--call-graph", "dwarf,8192", "-p", pid, "-o", data]
    else:
        command = ["perf", "stat", "-x", ",", "-p", pid, "-o", stat, "-e",
                   "cpu-clock,task-clock,cycles,instructions,branches,branch-misses,context-switches"]
    raw.with_suffix(".perf-command").write_text(
        portable(shlex.join(map(str, command)), scratch).replace(f" -p {pid}", " -p $WORKER_PID")
        + "\n"
    )
    log_path = raw.with_suffix(".perf-log")
    with log_path.open("w") as log:
        profiler = subprocess.Popen(command, cwd=external.ROOT, stdout=log, stderr=log)
        try:
            time.sleep(0.2)
            if profiler.poll() is not None:
                raise RuntimeError(f"perf {mode} failed: {log_path}")
            yield
        finally:
            if profiler.poll() is None:
                profiler.send_signal(signal.SIGINT)
                profiler.wait(10)
            log_path.write_text(portable(log_path.read_text(), scratch))
    if profiler.returncode not in (0, -signal.SIGINT, 128 + signal.SIGINT):
        raise RuntimeError(f"perf {mode} exited {profiler.returncode}: {log_path}")
    if mode == "record":
        report = external.checked(["perf", "report", "-i", data, "--stdio", "--no-children",
                                   "-g", "none", "--sort", "dso,symbol"]).stdout
        raw.with_suffix(".self").write_text(
            "\n".join(re.sub(r" {2,}", "  ", line.strip()) for line in portable(report, scratch).splitlines()) + "\n"
        )
        stacks = external.checked(["perf", "script", "-i", data, "--no-inline", "-F", "period,event,ip,sym,dso"])
        raw.with_suffix(".stacks.gz").write_bytes(gzip.compress(portable(stacks.stdout, scratch).encode(), mtime=0))
    else:
        stat.write_text(portable(stat.read_text(), scratch))


def run(args):
    args.output.mkdir(parents=True)
    peers = dict(args.server)
    if "nginx" in args.peers:
        peers["nginx"] = Path("/usr/sbin/nginx")
    if len(set(args.peers)) != len(args.peers) or not set(args.peers) <= peers.keys():
        raise ValueError("each peer needs a unique name and a server executable")
    if not external.cpu_list(args.single_cpu).isdisjoint(external.cpu_list(args.client_cpus)):
        raise ValueError("server and client CPU sets overlap")
    external.PEER = args.client
    manifest = {
        "revisions": dict(args.revision), "client": str(args.client), "peers": list(args.peers),
        "seconds": args.seconds, "trials": args.trials, "port": args.port, "mode": args.mode,
        "server_cpu": args.single_cpu, "client_cpus": args.client_cpus,
        "loadavg": Path("/proc/loadavg").read_text().strip(),
        "libc": os.confstr("CS_GNU_LIBC_VERSION"), "clock_ticks": external.CLOCK_TICKS,
        "executables": {},
    }
    for key, path in (("client", args.client), *peers.items()):
        with path.open("rb") as binary:
            manifest["executables"][key] = {"path": str(path), "sha256": hashlib.file_digest(binary, "sha256").hexdigest()}
    for command in (["uname", "-srmo"], ["lscpu"], ["gcc-14", "--version"], ["perf", "--version"],
                    ["curl", "-V"], ["openssl", "version"], ["/usr/sbin/nginx", "-V"]):
        result = external.checked(command)
        manifest[command[0]] = (result.stdout + result.stderr).strip()

    rows = []
    args.profile = None
    with tempfile.TemporaryDirectory(prefix="run-", dir=args.output.parent) as tmp:
        scratch = Path(tmp).resolve()
        counter_path = scratch / "counters"
        counter_bytes = bytes(8 * len(CALLS))
        counter_path.write_bytes(counter_bytes)

        def config(peer, mode, workers, port, fixture, cert, key):
            if peer == "nginx":
                command, text = ORIGINAL_CONFIG(peer, mode, workers, port, fixture, cert, key)
            else:
                command, text = [peers[peer], mode, port, workers, cert, key], None
            if args.mode == "calls":
                command = ["env", f"LD_PRELOAD={args.counts.resolve()}", f"PACE_BENCH_COUNTERS={counter_path}", *command]
            return command, text

        @contextlib.contextmanager
        def profile(pid, fixture, raw, _enabled):
            if args.mode in ("record", "stat"):
                with trace(args.mode, pid, fixture, raw):
                    yield
            elif args.mode == "calls":
                # The sockets have been warmed before resetting the shared counters.
                with counter_path.open("r+b") as mapping:
                    mapping.write(counter_bytes)
                yield
                counters = dict(zip(CALLS, struct.unpack("=" + "Q" * len(CALLS), counter_path.read_bytes())))
                raw.with_suffix(".calls").write_text(json.dumps(counters, indent=2) + "\n")
            else:
                yield

        external.http_config = config
        external.profile = profile
        certs = external.make_fixtures(scratch, manifest)
        (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        with (args.output / "trials.jsonl").open("w") as ledger:
            for trial in range(args.trials):
                for peer in external.rotation(args.peers, trial):
                    raw = args.output / f"{trial + 1}-{peer}"
                    row = {"case": CASE, "trial": trial + 1, "peer": peer}
                    try:
                        row.update(external.run_http(args, peer, CASE, scratch, raw, certs))
                    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as failure:
                        row["error"] = portable(str(failure), scratch)
                    print(json.dumps(row), flush=True)
                    ledger.write(json.dumps(row) + "\n")
                    ledger.flush()
                    rows.append(row)
    external.save_summary(args.output, rows)
    return int(any("error" in row for row in rows))


def assignment(value):
    key, sep, item = value.partition("=")
    if not sep or not key or not item:
        raise argparse.ArgumentTypeError("expected NAME=VALUE")
    return key, item


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("peers", nargs="+")
    parser.add_argument("--server", type=assignment, action="append", default=[])
    parser.add_argument("--revision", type=assignment, action="append", default=[])
    parser.add_argument("--client", type=Path, default=external.PEER)
    parser.add_argument("--counts", type=Path, default=Path("build/udp_counts.so"))
    parser.add_argument("--mode", choices=("plain", "record", "stat", "calls"), default="plain")
    parser.add_argument("--trials", type=int, default=9)
    parser.add_argument("--seconds", type=int, default=2)
    parser.add_argument("--port", type=int, default=38443)
    parser.add_argument("--single-cpu", default="4")
    parser.add_argument("--client-cpus", default="8-15")
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.server = [(key, Path(value)) for key, value in args.server]
    args.server.extend((key, path) for key, path in (("parent", external.PEER), ("v061", RELEASE))
                       if key in args.peers and key not in dict(args.server))
    return run(args)


if __name__ == "__main__":
    raise SystemExit(main())
