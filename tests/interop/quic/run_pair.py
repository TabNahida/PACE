"""Run one P6 client/server pair with the pinned upstream QUIC Interop Runner."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True, help="checkout of the pinned runner")
    parser.add_argument("--peer", choices=["quic-go", "ngtcp2", "quiche", "msquic", "picoquic"], required=True)
    parser.add_argument("--role", choices=["client", "server"], required=True, help="PACE's role")
    parser.add_argument("--output", type=Path, required=True, help="new directory for runner JSON and logs")
    parser.add_argument("--image", default="pace-qir:local")
    parser.add_argument("--peer-image", help="explicit local build of this peer")
    parser.add_argument("--tests", default="onlyTests", help="onlyTests or comma-separated upstream names")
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

    peer_image = args.peer_image or image(args.peer)
    server, client = ("pace", args.peer) if args.role == "server" else (args.peer, "pace")
    out.mkdir(parents=True, exist_ok=False)
    report = out / "result.json"
    with tempfile.TemporaryDirectory(prefix="pace-qir-") as tmp:
        work = Path(tmp)
        # Upstream reads certificates, Compose configuration and its registry relative to cwd.
        for name in ("certs.sh", "cert_config.txt", "docker-compose.yml", "empty.env"):
            (work / name).symlink_to(runner / name)
        implementations = json.loads((runner / "implementations_quic.json").read_text())
        implementations[args.peer]["image"] = peer_image
        implementations["pace"] = {"role": "both", "image": args.image, "url": ""}
        (work / "implementations_quic.json").write_text(json.dumps(implementations))
        # The multiplexing case serves 1,999 files. Some peers cache an open descriptor per file.
        override = {"services": {
            "sim": {"image": image("quic-network-simulator")},
            "server": {"ulimits": {"nofile": 8192}},
            "client": {"ulimits": {"nofile": 8192}},
        }}
        (work / "docker-compose.override.yml").write_text(json.dumps(override))
        # Use a fixed Compose project so repeated runs reuse the upstream networks.
        result = subprocess.run(
            [sys.executable, runner / "run.py", "-s", server, "-c", client, "-n", f"pace,{args.peer}",
             "-t", args.tests, "-l", out / "logs", "-j", report],
            cwd=work, env={**os.environ, "COMPOSE_PROJECT_NAME": "pace-qir"},
        )
    if not report.is_file():
        return result.returncode or 1
    data = json.loads(report.read_text())
    if data["clients"] != [client] or data["servers"] != [server] or len(data["results"]) != 1:
        raise ValueError("runner reported an unexpected client/server pair")
    rows = data["results"][0]
    names = {row["name"] for row in rows}
    expected = {v["name"] for v in data["tests"].values()} if args.tests == "onlyTests" else set(args.tests.split(","))
    if not rows or names != expected or len(names) != len(rows) or (args.tests == "onlyTests" and len(rows) != 22):
        raise ValueError("incomplete or unexpected runner matrix")
    for row in rows:
        print(f"{client} -> {server}  {row['name']}  {row['result']}", flush=True)
    # A run may finish with peer-declared unsupported tests or skip a noncompliant endpoint.
    # Keep both visible in the JSON and require a positive verdict for every requested cell.
    return result.returncode or int(any(row["result"] != "succeeded" for row in rows))


if __name__ == "__main__":
    sys.exit(main())
