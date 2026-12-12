"""Render the pinned QUIC Interop Runner's pair artifacts as a GitHub job summary."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import sys


PEERS = ("quic-go", "ngtcp2", "quiche", "msquic", "picoquic")
ROLES = ("client", "server")
# Keep the expected axes independent of the results. Even an interrupted run has a known denominator.
CASES = (
    "handshake", "transfer", "longrtt", "chacha20", "multiplexing", "retry", "resumption", "zerortt",
    "http3", "blackhole", "keyupdate", "ecn", "amplificationlimit", "handshakeloss", "transferloss",
    "handshakecorruption", "transfercorruption", "ipv6", "v2", "rebind-port", "rebind-addr", "connectionmigration",
)
MARKS = {"succeeded": "✓", "failed": "✗", "unsupported": "—", "missing": "?"}


def read_pair(path, peer, role, cases):
    """Do not count a different direction, duplicate verdicts or a malformed artifact as evidence."""
    data = json.loads(path.read_text(encoding="utf-8"))
    client, server = ("pace", peer) if role == "client" else (peer, "pace")
    if data["clients"] != [client] or data["servers"] != [server]:
        raise ValueError("unexpected client/server pair")
    rows, = data["results"]
    cells = {}
    for row in rows:
        name, verdict = row["name"], row["result"]
        if name not in cases or name in cells or verdict not in ("succeeded", "failed", "unsupported"):
            raise ValueError("unexpected case, duplicate case or invalid verdict")
        cells[name] = verdict
    return cells


def matrix(directory, peers, cases):
    cells = {}
    for role in ROLES:
        for peer in peers:
            path = directory / f"qir-{peer}-pace-{role}" / "result.json"
            try:
                verdicts = read_pair(path, peer, role, cases)
            except (OSError, ValueError, KeyError, TypeError) as error:
                print(f"{path}: {error}", file=sys.stderr)
                verdicts = {}
            for name in cases:
                cells[role, peer, name] = verdicts.get(name, "missing")
    return cells


def render(cells, peers, cases, source):
    totals = Counter(cells.values())
    suite = "HTTP/3 smoke test" if cases == ("http3",) else "full functional matrix"
    lines = [
        f"## QUIC Interop Runner · {suite}",
        "",
        source,
        "",
        f"**{totals['succeeded']} of {len(cells)} passed** · {totals['failed']} failed · "
        f"{totals['unsupported']} unsupported · {totals['missing']} missing",
        "",
        "Each cell shows **PACE client / PACE server** against the named peer.",
        "✓ passed · ✗ failed · — unsupported · ? missing or invalid result",
        "",
        "| Test | " + " | ".join(peers) + " |",
        "|:--|" + ":--:|" * len(peers),
    ]
    for name in cases:
        row = [" / ".join(MARKS[cells[role, peer, name]] for role in ROLES) for peer in peers]
        lines.append(f"| `{name}` | " + " | ".join(row) + " |")
    if len(cases) > 1:
        passed = [" / ".join(str(sum(cells[role, peer, name] == "succeeded" for name in cases))
                             for role in ROLES) for peer in peers]
        lines.append(f"| **Passed out of {len(cases)}** | " + " | ".join(passed) + " |")
    lines.extend([
        "",
        "These are the runner's pairwise verdicts. A failure alone does not identify which endpoint caused it.",
        "See the run's `qir-<peer>-pace-<role>` artifacts for the JSON and case logs.",
    ])
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="downloaded pair artifacts, one directory per artifact")
    parser.add_argument("--suite", required=True, choices=("http3", "full"))
    parser.add_argument("--revision", required=True, help="tested PACE commit")
    parser.add_argument("--run", required=True, type=int, help="GitHub Actions run ID")
    parser.add_argument("--attempt", default=1, type=int)
    args = parser.parse_args()
    repo = os.environ.get("GITHUB_REPOSITORY", "TabNahida/PACE")
    base = f"https://github.com/{repo}"
    source = (f"[PACE `{args.revision[:8]}`]({base}/commit/{args.revision}) · "
              f"[Run {args.run}, attempt {args.attempt}]({base}/actions/runs/{args.run}/attempts/{args.attempt}) · "
              f"[Pinned runner and peers]({base}/blob/{args.revision}/tests/interop/peers.json)")
    peers, cases = (PEERS, CASES) if args.suite == "full" else (PEERS[:3], ("http3",))
    cells = matrix(args.directory, peers, cases)
    print(render(cells, peers, cases, source))
    # run_pair.py enforces the verdicts. Fail this job only if the reporting inputs are incomplete.
    return int("missing" in cells.values())


if __name__ == "__main__":
    sys.exit(main())
