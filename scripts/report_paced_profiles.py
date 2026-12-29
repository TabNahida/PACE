#!/usr/bin/env python3
"""Check and render the archived Linux gateway feature trials."""
import argparse
from collections import defaultdict
import gzip
import json
import math
from pathlib import Path
import re
from statistics import median

from report_paced_matrix import RESULTS, pack, require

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


def backend_list(profile):
    shared = ["epoll", "io_uring", "nginx"]
    if profile in ("plain", "tls", "h2", "upload", "slow", "persistent"):
        shared.append("pingora")
    return shared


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


def sequence(names, workers, repeats):
    for name in names:
        choices = backend_list(name)
        for count in workers:
            for index in range(repeats):
                pos = index % len(choices)
                for backend in choices[pos:] + choices[:pos]:
                    yield name, backend, count, index + 1


def validate_trial(row, job, seconds):
    name, backend, workers, index = job
    require((row["profile"], row["frontend"], row["workers"], row["trial"]) == job,
            "missing, duplicate or out-of-order trial")
    config = PROFILES[name]
    require(row["settings"] == config and row["validated"] is True and row["errors"] == 0,
            "wrong settings or failed trial")
    require(math.isfinite(row["elapsed"]) and row["elapsed"] >= seconds, "trial too short")
    dials = config["connections"]
    expected = dials * config["streams"] * seconds * 1000 // config["period_ms"]
    require(row["dials"] == 4 * dials and row["completed"] == 4 * expected, "unexpected reconnection or load")
    require(len(row["clients"]) == 4, "missing load process")
    for client in row["clients"]:
        require(client["completed"] == expected and client["dials"] == dials and
                seconds <= client["seconds"] <= row["elapsed"] + .001, "incorrect client counters")
    prev = 0
    for key in ("p50", "p95", "p99"):
        measured, scheduled = row["service_us"][key], row["scheduled_us"][key]
        require(0 < measured <= scheduled and prev <= scheduled and math.isfinite(scheduled), "incorrect latency")
        prev = scheduled
    timings = row["service_us"]
    require(timings["p50"] <= timings["p95"] <= timings["p99"], "unordered service percentiles")
    rate = check_counts(name, config, row["completed"], row["origin_warmup"], row["origin_totals"])
    require(row["proxy_hit_rate"] == rate, "incorrect cache hit fraction")
    expected_roles = {"frontend", "client0", "client1", "client2", "client3"}
    if not name.startswith("static"):
        expected_roles.update(("origin0", "origin1"))
    require(set(row["usage"]) == expected_roles, "missing resource counters")
    for role, item in row["usage"].items():
        minimum = workers + 1 if role == "frontend" and backend == "nginx" else 1
        require(item["processes"] >= minimum and 0 <= item["cpu_seconds"] <= row["elapsed"] * 4 + .1 and
                item["peak_rss_bytes"] > 0, "invalid resource counters")
    if backend in ("epoll", "io_uring"):
        descriptors = row["descriptors"]
        require(descriptors[backend + "_fds"] == workers and sum(descriptors.values()) == workers,
                "unexpected I/O backend")
    else:
        require(row["descriptors"] is None, "unexpected PACE descriptor counts")


def validate_run(data, profiles):
    plan = data["plan"]
    selected = plan["workers"], plan["seconds"], plan["repeats"]
    require(plan["local"] is False and selected in (([1, 4], 30, 5), ([4], 20, 3)) and
            plan["profiles"] == list(profiles), "incomplete Linux plan")
    require(plan["affinity"] == {"frontend": [0, 1, 2, 3], "clients": [8, 9, 10, 11],
                                 "origins": [[4, 5], [6, 7]]}, "incorrect affinity")
    require(plan["platform"].startswith("Linux") and plan["go_version"].startswith("go") and
            plan["clock_ticks_per_second"] > 0, "incomplete runtime metadata")
    require(all(re.fullmatch("[a-f0-9]{64}", plan["sha256"][name])
                for name in ("paced", "nginx", "pingora", "traffic", "runner", "load_source", "shared")),
            "missing binary or source hashes")
    require({"http1", "tls", "http2", "io_uring"} <= set(plan["paced"]["features"]), "missing PACE features")
    jobs = list(sequence(plan["profiles"], plan["workers"], plan["repeats"]))
    require(len(data["trials"]) == len(jobs), "wrong trial count")
    for job, row in zip(jobs, data["trials"]):
        validate_trial(row, job, plan["seconds"])


def validate(data):
    validate_run(data, PROFILES)
    if "h2_recheck" in data:
        repeat = data["h2_recheck"]
        validate_run(repeat, ["h2"])
        before, after = data["plan"], repeat["plan"]
        replacement = after["sha256"]["paced"]
        require(before["sha256"]["paced"] != replacement, "same paced executable in HTTP/2 recheck")
        expected = before | {"profiles": ["h2"], "sha256": before["sha256"] | {"paced": replacement}}
        require(after == expected, "HTTP/2 recheck changed other binaries or settings")


def h2_comparison(data):
    repeat = data["h2_recheck"]
    count = sum(row["completed"] for row in repeat["trials"])
    lines = ["", "## HTTP/2 recheck", "",
             f"The {len(repeat['trials'])} additional trials verified {count:,} requests with zero errors and "
             "no client reconnections. Only the paced executable changed. These trials ran after the original "
             "series. The unchanged nginx and Pingora rows show run-to-run variation. The initial HTTP/2 "
             "measurements below remain separate.", "",
             "| Workers | Front end | Req/s | Service p50 µs | Service p99 µs | Scheduled p99 µs |",
             "|--:|:--|--:|--:|--:|--:|"]
    for workers in data["plan"]["workers"]:
        for backend in backend_list("h2"):
            def measure(run, key):
                return median(key(r) for r in run["trials"] if r["profile"] == "h2" and
                              r["frontend"] == backend and r["workers"] == workers)

            def change(key, fmt=","):
                return f"{measure(data, key):{fmt}} → {measure(repeat, key):{fmt}}"

            fields = [change(lambda r: r["completed"] / r["elapsed"], ",.1f"),
                      change(lambda r: r["service_us"]["p50"]), change(lambda r: r["service_us"]["p99"]),
                      change(lambda r: r["scheduled_us"]["p99"])]
            lines.append(f"| {workers} | `{backend}` | " + " | ".join(fields) + " |")
    return lines


def upstream(rows):
    new = forwarded = 0
    for row in rows:
        for start, end in zip(row["origin_warmup"], row["origin_totals"]):
            new += end["connections"] - start["connections"]
            forwarded += end["requests"] - start["requests"]
    percent = f"{100 * (1 - new / forwarded):.4f}" if forwarded else "—"
    if rows[0]["proxy_hit_rate"] is None:
        return percent, "—"
    return percent, f"{100 * (1 - forwarded / sum(r['completed'] for r in rows)):.4f}"


def render(data):
    validate(data)
    groups = defaultdict(list)
    total = 0
    for row in data["trials"]:
        groups[row["profile"], row["workers"], row["frontend"]].append(row)
        total += row["completed"]
    plan = data["plan"]
    lines = ["# Controlled-load feature trials", "",
             f"{len(data['trials'])} trials completed {total:,} verified requests with zero errors and no "
             f"client reconnections. Each row gives medians over {plan['repeats']} trials of {plan['seconds']} s. "
             "Range is the minimum and "
             "maximum completed requests per elapsed second. Compare cost and latency at the offered rate. "
             "These rates do not estimate capacity.", "",
             "Service time starts when a client dispatches a request and ends after it checks the entire response. "
             "Scheduled p99 also includes late dispatch. Reuse and proxy hit percentages pool the measured "
             "origin counts after warmup. A dash means the metric does not apply or no request reached an origin. "
             "RSS adds process high-water marks. The CPU accounting tick is "
             f"{1000 / plan['clock_ticks_per_second']:g} ms, which limits precision at low rates. "
             "See [setup and limitations](README.md)."]
    if "h2_recheck" in data:
        lines.extend(h2_comparison(data))
    for name, config in PROFILES.items():
        count = 4 * config["connections"]
        offered = 1000 * count * config["streams"] / config["period_ms"]
        lines.extend(["", f"## `{name}`, {count} connections, {offered:g} scheduled requests/s", "",
                      "| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | Scheduled p99 µs | "
                      "CPU µs/req | RSS MiB | Reuse % | Proxy hit % |",
                      "|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|"])
        for workers in plan["workers"]:
            for backend in backend_list(name):
                rows = groups[name, workers, backend]
                rps = [r["completed"] / r["elapsed"] for r in rows]
                service = [median(r["service_us"][k] for r in rows) for k in ("p50", "p95", "p99")]
                tail = median(r["scheduled_us"]["p99"] for r in rows)
                cpu = median(r["usage"]["frontend"]["cpu_seconds"] * 1e6 / r["completed"] for r in rows)
                rss = median(r["usage"]["frontend"]["peak_rss_bytes"] for r in rows) / 2**20
                reuse, hits = upstream(rows)
                lines.append(f"| {workers} | `{backend}` | {median(rps):,.1f} | {min(rps):,.1f}–{max(rps):,.1f} | "
                             f"{service[0]:,} | {service[1]:,} | {service[2]:,} | {tail:,} | {cpu:.2f} | "
                             f"{rss:.2f} | {reuse} | {hits} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--source", type=Path, help="Original PACE 1.3.0 profile data")
    mode.add_argument("--check", action="store_true")
    parser.add_argument("--h2-recheck", type=Path, help="Additional run with --profiles h2 and a new paced executable")
    parser.add_argument("--output", type=Path, default=RESULTS)
    args = parser.parse_args()
    if args.h2_recheck and not args.source:
        parser.error("--h2-recheck requires --source")
    archive = args.output / "profiles.json.gz"
    table = args.output / "profiles.md"
    data = json.loads(args.source.read_bytes() if args.source else gzip.decompress(archive.read_bytes()))
    if args.h2_recheck:
        data["h2_recheck"] = json.loads(args.h2_recheck.read_bytes())
    text = render(data)
    if args.check:
        if text != table.read_text(encoding="utf-8"):
            raise SystemExit("profiles.md is stale")
    else:
        args.output.mkdir(parents=True, exist_ok=True)
        if args.source:
            archive.write_bytes(pack(data))
        table.write_text(text, encoding="utf-8")
    print(text.splitlines()[2])


if __name__ == "__main__":
    main()
