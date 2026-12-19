#!/usr/bin/env python3
"""Summarize the sanitized JSON reports from tests/interop/webrtc_{browser,nat}.py."""

import argparse
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import re
from statistics import median


RESULTS = Path(__file__).resolve().parents[1] / "tests/results/webrtc-1.3.0"
STAGES = {"websocket", "signaled", "ice", "dtls", "dcep", "offline", "transfer"}
PHASES = {"listener", "signaling", "sdp", "ice", "dtls", "sctp-dcep", "delivery", "restart",
          "signaling-close", "transfer", "verification", "complete"}
CANDIDATES = {"host", "srflx", "prflx", "relay"}
BASE = {"browser", "version", "offer", "trial", "ok", "phase", "profiles", "elapsed_ms"}
INITIAL = {"backend", "local", "remote", "mdns", "mdns_lookups"}
RESTART = {"restart", "restart_remote", "restart_mdns", "restart_lookups"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def validate(data):
    """Reject partial repetitions, unknown fields and inconsistent successful samples."""
    require(set(data) == {"schema", "attempts"} and data["schema"] == 1 and data["attempts"], "invalid report")
    values = data["attempts"]
    seen = set()
    versions = {}
    for row in values:
        require(BASE <= row.keys() <= BASE | INITIAL | RESTART | {"retransmissions"}, "unknown or missing fields")
        require(row["browser"] in {"chromium", "firefox"} and re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,3}", row["version"]),
                "invalid browser")
        require(versions.setdefault(row["browser"], row["version"]) == row["version"], "mixed browser versions")
        require(type(row["ok"]) is bool and row["ok"] == (row["phase"] == "complete")
                and row["phase"] in PHASES and type(row["profiles"]) is bool, "inconsistent outcome")
        require(type(row["trial"]) is int and 1 <= row["trial"] <= 100, "invalid repetition")
        key = row["browser"], row["offer"], row["trial"]
        require(key not in seen, "duplicate attempt")
        seen.add(key)
        time = row["elapsed_ms"]
        require(time.keys() <= STAGES | {"restart", "restarted"} and all(
            type(t) in (float, int) and math.isfinite(t) and t >= 0 for t in time.values()), "invalid time")
        for fields, local, remote, hits, count in [
                (INITIAL, "local", "remote", "mdns", "mdns_lookups"),
                (RESTART, "restart", "restart_remote", "restart_mdns", "restart_lookups")]:
            if fields & row.keys():
                require(fields <= row.keys() and row[local] in CANDIDATES and row[remote] in CANDIDATES
                        and type(row[hits]) is int and type(row[count]) is int and 0 <= row[hits] <= row[count],
                        "inconsistent candidate pair")
        if "backend" in row:
            require(row["backend"] in {"kqueue", "epoll", "io_uring"}, "unknown I/O backend")
        if "retransmissions" in row:
            require(type(row["retransmissions"]) is int and row["retransmissions"] >= 0, "invalid retransmissions")
        if row["ok"]:
            require(INITIAL | {"retransmissions"} <= row.keys() and STAGES <= time.keys(), "incomplete success")
            require(time["websocket"] <= time["signaled"] <= time["dtls"] <= time["dcep"]
                    <= time["offline"] <= time["transfer"] and time["ice"] <= time["transfer"], "unordered times")
            if "restart" in row or {"restart", "restarted"} & time.keys():
                require(RESTART <= row.keys() and time["dcep"] <= time.get("restart", -1)
                        <= time.get("restarted", -1) <= time["offline"], "inconsistent restart")
    require(len({r["backend"] for r in values if "backend" in r}) <= 1, "mixed backends")
    require(len({r["profiles"] for r in values}) == 1, "mixed profile options")
    require(len({"restart" in r for r in values if r["ok"]}) <= 1, "mixed restart options")
    expected = {(b, offer, i) for b in versions for offer in ("browser-offer", "pace-offer")
                for i in range(1, max(r["trial"] for r in values) + 1)}
    require(expected == seen, "missing browser or offer direction in a repetition")
    return values


def path(row):
    initial = row["local"] + "/" + row["remote"]
    if "restart" in row:
        return initial + " → " + row["restart"] + "/" + row["restart_remote"]
    return initial


def counts(values):
    return ", ".join(f"{name} × {n}" for name, n in sorted(Counter(values).items())) or "–"


def failure_stage(row):
    # Early harnesses also marked signaling "offline" when an ICE restart
    # timed out. Keep the original record and identify its unfinished stage.
    timings = row["elapsed_ms"]
    if "restart" in timings and "restarted" not in timings:
        return "restart"
    # Older drivers inferred DTLS from browser ICE alone. The backend is
    # recorded when PACE confirms the selected pair and its peer address.
    if row["phase"] == "dtls" and "ice" in timings and "backend" not in row:
        return "ice"
    return row["phase"]


def table(name, data):
    rows = validate(data)
    backend = next((r["backend"] for r in rows if "backend" in r), "unknown")
    profiles = "all six delivery modes" if rows[0]["profiles"] else "reliable ordered channels"
    good = [r for r in rows if r["ok"]]
    relayed = sum("relay" in (r.get("restart", r["local"]), r.get("restart_remote", r["remote"])) for r in good)
    lines = [f"## [{name.stem}]({name.name})", "",
             f"{backend}, {profiles}. Final paths across {len(rows)} attempts included "
             f"{len(good) - relayed} direct and {relayed} relayed successes. {len(rows) - len(good)} failed.", "",
             "| Browser | Offer | Passed | ICE | DTLS | DCEP | Restart | Total | Retransmits | Selected pairs | Failures |",
             "|:--|:--|--:|--:|--:|--:|--:|--:|--:|:--|:--|"]
    groups = defaultdict(list)
    for row in rows:
        groups[row["browser"], row["version"], row["offer"]].append(row)
    for (browser, version, offer), attempts in sorted(groups.items()):
        passed = [r for r in attempts if r["ok"]]
        times = [r["elapsed_ms"] for r in passed]

        def duration(stage):
            samples = [t[stage] - (t["restart"] if stage == "restarted" else 0) for t in times if stage in t]
            return f"{median(samples):,.1f}" if samples else "–"

        cells = [f"{browser} {version}", offer.split("-")[0], f"{len(passed)}/{len(attempts)}",
                 *(duration(stage) for stage in ("ice", "dtls", "dcep", "restarted", "transfer")),
                 str(sum(r["retransmissions"] for r in passed)) if passed else "–", counts(map(path, passed)),
                 counts(failure_stage(r) for r in attempts if not r["ok"])]
        lines.append("| " + " | ".join(cells) + " |")
    return lines


def render(directory):
    files = sorted(directory.glob("*.json"))
    require(files, "no browser reports")
    lines = ["# WebRTC browser measurements", "",
             "Times are medians in ms over successful attempts, measured by the browser. ICE, DTLS, DCEP and "
             "total transfer times start at the click and include signaling. Restart measures just the interval "
             "between the restart request and PACE confirming the new path. All transfers finish after signaling "
             "closes. Retransmits sum PACE SCTP DATA retransmissions across successful attempts.", "",
             "Pairs list the PACE and browser candidates in that order. An arrow marks a restart. Outcomes use "
             "the final path. A relay at either end counts as relayed. Failure stages indicate the first incomplete "
             "check. See the [test conditions](README.md) before comparing runs."]
    for file in files:
        require(re.fullmatch(r"[a-z0-9_-]+\.json", file.name), "invalid scenario name")
        try:
            lines += ["", *table(file, json.loads(file.read_text(encoding="utf-8")))]
        except (KeyError, TypeError, ValueError) as error:
            raise ValueError(f"{file.name}: {error}") from error
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", nargs="?", type=Path, default=RESULTS)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    text = render(args.directory)
    output = args.directory / "measurements.md"
    if args.check:
        require(output.read_text(encoding="utf-8") == text, "outdated WebRTC measurements")
    else:
        output.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    main()
