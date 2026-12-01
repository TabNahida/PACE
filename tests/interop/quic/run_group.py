"""Run several QUIC implementations against each other in one pinned upstream runner invocation.

Unlike run_pair.py, one invocation covers many pairs, so the runner's own post-processing applies to the
peers: a client (or server) that fails a case against every server (or client) has that case marked
unsupported. PACE is exempt, so it never gains a verdict this way.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

PEERS = ["quic-go", "ngtcp2", "quiche", "msquic", "picoquic"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True, help="checkout of the pinned runner")
    parser.add_argument("--servers", required=True, help="comma-separated names, including pace")
    parser.add_argument("--clients", required=True, help="comma-separated names, including pace")
    parser.add_argument("--tests", required=True, help="comma-separated upstream test names")
    parser.add_argument("--output", type=Path, required=True, help="new directory for runner JSON and logs")
    parser.add_argument("--image", default="pace-qir:local")
    args = parser.parse_args()
    runner = args.runner.resolve()
    out = args.output.resolve()
    manifest = Path(__file__).resolve().parents[1] / "peers.json"
    pins = {peer["name"]: peer for peer in json.loads(manifest.read_text())["peers"]}
    revision = subprocess.check_output(["git", "-C", runner, "rev-parse", "HEAD"], text=True).strip()
    if revision != pins["quic-interop-runner"]["version"]:
        parser.error(f"unexpected runner revision {revision}")

    def image(name):
        return pins[name]["source"] + "@" + pins[name]["version"]

    names = set(args.servers.split(",")) | set(args.clients.split(","))
    if not names <= set(PEERS) | {"pace"}:
        parser.error("unknown implementation")
    out.mkdir(parents=True, exist_ok=False)
    report = out / "result.json"
    with tempfile.TemporaryDirectory(prefix="pace-qir-") as tmp:
        work = Path(tmp)
        for name in ("certs.sh", "cert_config.txt", "docker-compose.yml", "empty.env"):
            (work / name).symlink_to(runner / name)
        implementations = json.loads((runner / "implementations_quic.json").read_text())
        for peer in PEERS:
            implementations[peer]["image"] = image(peer)
        implementations["pace"] = {"role": "both", "image": args.image, "url": ""}
        (work / "implementations_quic.json").write_text(json.dumps(implementations))
        override = {"services": {
            "sim": {"image": image("quic-network-simulator")},
            "server": {"ulimits": {"nofile": 8192}},
            "client": {"ulimits": {"nofile": 8192}},
        }}
        (work / "docker-compose.override.yml").write_text(json.dumps(override))
        result = subprocess.run(
            [sys.executable, runner / "run.py", "-s", args.servers, "-c", args.clients, "-n", "pace",
             "-t", args.tests, "-l", out / "logs", "-j", report],
            cwd=work, env={**os.environ, "COMPOSE_PROJECT_NAME": "pace-qir"},
        )
    if not report.is_file():
        return result.returncode or 1
    data = json.loads(report.read_text())
    clients, servers = data["clients"], data["servers"]
    for index, rows in enumerate(data["results"]):
        client, server = clients[index // len(servers)], servers[index % len(servers)]
        for row in rows:
            print(f"{client} -> {server}  {row['name']}  {row['result']}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
