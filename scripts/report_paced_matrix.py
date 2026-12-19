#!/usr/bin/env python3
"""Validate and render the Linux gateway matrix. Recompute all metrics from individual trials."""

import argparse
import gzip
import io
import json
import math
import re
from pathlib import Path
from statistics import median
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / "benchmarks/results/paced-1.3.0-linux"
SITE = ("paced-epoll", "app-epoll", "paced-io_uring", "app-io_uring", "nginx", "pingora")
FOCUSED = ("paced-epoll", "paced-io_uring", "nginx", "pingora")
FIXED = ("epoll", "io_uring", "nginx", "pingora")
BUFFERS = ("nginx", "nginx-stream")
REPEATS = 6  # Three paired comparisons in each order, separate from the original rotation.
SOURCES = {"apps/paced/main.cpp", "benchmarks/http_gateway.cpp", "benchmarks/http_load.cpp",
           "benchmarks/pingora/Cargo.lock", "benchmarks/pingora/src/main.rs", "include/pace/version.hpp",
           "xmake/options.lua", "xmake/targets.lua"}


def preflight(focused=False):
    for size in ((4096, 65536) if focused else (4096, 64, 65536)):
        yield f"headroom4-{size}", ("proxy_site", ("paced-epoll", "paced-io_uring", "nginx"), size, 256, (4,), 0)


def cases(focused=False):
    if focused:
        for size, connections, workers in [(4096, 32, (1, 4)), (4096, 256, (4,)), (65536, 32, (4,))]:
            yield f"site-{size}-{connections}", ("proxy_site", FOCUSED, size, connections, workers, 0)
        return
    for size in (4096, 64, 65536):
        for connections in (32, 256):
            for scenario, names in (("proxy_site", SITE), ("proxy_fixed", FIXED)):
                yield f"{scenario}-{size}-{connections}", (scenario, names, size, connections, (1, 4), 0)
    yield "buffering", ("proxy_site", BUFFERS, 65536, 32, (1, 4), 0)
    for workers, rate in [(1, 30000), (4, 80000)]:
        yield f"rate-{workers}", ("proxy_site", SITE, 4096, 32, (workers,), rate)


def require(test, message):
    if not test:
        raise ValueError(message)


def validate_trial(row, scenario, backend, workers, index, size, connections, rate, seconds=30):
    require((row["scenario"], row["backend"], row["workers"], row["trial"]) ==
            (scenario, backend, workers, index), "missing, duplicate or out-of-order trial")
    require(row["validated"] is True and row["errors"] == 0, "response verification failed")
    require(row["payload_bytes"] == size and row["connections"] == connections, "wrong load")
    require(row["cpu_affinity"] == {"frontend": list(range(workers)), "origins": [[4, 5], [6, 7]],
                                    "load": [8, 9, 10, 11]}, "CPU layout changed")
    require(row["origin_worker_backends"] == [["epoll", "epoll"], ["epoll", "epoll"]], "wrong origin backend")
    require(len(row["origin_cpu_seconds"]) == 2 and min(row["origin_cpu_seconds"]) > 0, "missing origin CPU")
    if backend in FIXED[:2]:
        require(row["server_worker_backends"] == [backend] * workers, "wrong fixed-route backend")
    elif backend.startswith(("paced-", "app-")):
        fds = row["frontend_descriptors"]
        expected = backend.split("-")[1]
        require(fds[expected + "_fds"] == workers and sum(fds.values()) == workers, "wrong site backend")
    require(row["resource_measurement"]["valid"] and row["server_cpu_seconds"] > 0
            and row["server_process_high_water_rss_bytes"] > 0, "incomplete process counters")
    count = row["completed_requests"]
    require(row["elapsed_seconds"] >= seconds and count > 0 and math.isclose(row["requests_per_second"],
            count / row["elapsed_seconds"]), "bad elapsed time or request rate")
    require(row["offered_requests_per_second"] == (rate or None) and (not rate or count == seconds * rate),
            "scheduled arrivals incomplete")
    require(0 <= row["p50_us"] <= row["p95_us"] <= row["p99_us"], "latencies not monotonic")
    clients = row["clients"]
    require(len(clients) == 4 and sum(c["completed_requests"] for c in clients) == count,
            "load generator counts differ")
    require(all(c["validated"] and c["elapsed_seconds"] >= seconds and c["client_cpu_seconds"] > 0 and
                c["connections"] == connections // 4 and c["payload_bytes"] == size for c in clients),
            "incomplete client")
    require(math.isclose(sum(c["header_bytes"] for c in clients) / count, row["response_header_bytes"]),
            "response header counts differ")
    origins = row["origin_requests_including_warmup"]
    opens = row["origin_connections_including_warmup"]
    require(len(origins) == len(opens) == 2 and sum(origins) == count + 200 * connections
            and all(0 < new <= requests for new, requests in zip(opens, origins)), "origin counts differ")
    require(math.isclose(1 - sum(opens) / sum(origins), row["upstream_reuse_including_warmup"]),
            "inconsistent upstream reuse")


def validate_case(case, expected, repeats=5, seconds=30):
    scenario, names, size, connections, workers, rate = expected
    workload = case["workload"]
    require(case["schema"] == 3 and workload["detailed"] and workload["seconds"] == seconds and
            workload["warmup"] == 200 and workload["repeats"] == repeats and workload["load_processes"] == 4 and
            workload["scenarios"] == scenario and workload["backends"] == ",".join(names) and
            workload["workers"] == ",".join(map(str, workers)) and workload["rate"] == rate and
            workload["bytes"] == size and workload["connections"] == connections, "workload mismatch")
    require(len(case["trials"]) == repeats * len(names) * len(workers), "incomplete trial count")
    trials = iter(case["trials"])
    for n in workers:
        for trial in range(repeats):
            shift = trial % len(names)
            for backend in names[shift:] + names[:shift]:
                try:
                    validate_trial(next(trials), scenario, backend, n, trial + 1, size, connections, rate, seconds)
                except (KeyError, ValueError, TypeError) as e:
                    raise ValueError(f"{scenario} {size} B, {connections} connections, {n} workers, "
                                     f"{backend}, trial {trial+1}: {e}") from e


def read_case(file, raw, expected, repeats=5, seconds=30):
    # Store repeated environment metadata once. Omit the runner's derived
    # summaries. Replace the login-specific path in the invocation only.
    case = json.loads(file.read_bytes())
    validate_case(case, expected, repeats, seconds)
    env = case.pop("environment")
    require(raw.setdefault("environment", env) == env, "environment or executable changed")
    workload = case["workload"]
    base = workload["source"]
    workload["output"] = "$RESULTS/" + file.name
    for key, value in workload.items():
        if isinstance(value, str) and (value == base or value.startswith(base + "/")):
            workload[key] = "$PACE" + value[len(base):]
    case.pop("summaries", None)
    return case


def read_runs(directory, focused=False):
    raw = {"schema": 1, "cases": {}, "preflight": {}}
    for name, expected in preflight(focused):
        raw["preflight"][name] = read_case(directory / f"{name}.json", raw, expected, 1, 3)
    for name, expected in cases(focused):
        raw["cases"][name] = read_case(directory / f"{name}.json", raw, expected)
    return raw


def rechecks(flagged):
    for name, workers, backend in flagged:
        scenario, _, size, connections, _, rate = dict(cases())[name]
        peers = ("paced-" + backend, "app-" + backend)
        yield f"review-{name}-w{workers}-{backend}", (scenario, peers, size, connections, (workers,), rate)


def repeat_case(directory, binary_dir, name, expected):
    scenario, peers, size, connections, workers, rate = expected
    subprocess.run([
        sys.executable, ROOT / "scripts/run_gateway_benchmarks.py", "--pace", binary_dir / "pace_http_gateway",
        "--load", binary_dir / "pace_http_load", "--paced", binary_dir / "paced", "--nginx", "/usr/sbin/nginx",
        "--pingora", ROOT / "benchmarks/pingora/target/release/pingora-peer", "--frontend-cpus", "0,1,2,3",
        "--origin-cpus", "4,5", "6,7", "--load-cpus", "8,9,10,11", "--load-processes", "4",
        "--detailed", "--seconds", "30", "--warmup", "200", "--repeats", str(REPEATS), "--resume",
        "--scenarios", scenario, "--backends", ",".join(peers), "--workers", str(workers[0]),
        "--connections", str(connections), "--bytes", str(size), "--rate", str(rate),
        "--output", directory / f"{name}.json",
    ], check=True)


def pack(data):
    output = io.BytesIO()
    with gzip.GzipFile(fileobj=output, mode="wb", mtime=0) as stream:
        stream.write(json.dumps(data, sort_keys=True, separators=(",", ":"), allow_nan=False).encode())
    return output.getvalue()


def stats(rows):
    rates = [r["requests_per_second"] for r in rows]

    def middle(key):
        return median(r[key] for r in rows)

    def origin_skew(row):
        counts = row["origin_requests_including_warmup"]
        return 100 * abs(counts[0] / sum(counts) - 0.5)

    return {
        "rps": median(rates), "min": min(rates), "max": max(rates),
        "p50": middle("p50_us"), "p95": middle("p95_us"), "p99": middle("p99_us"),
        "cpu": median(r["server_cpu_seconds"] * 1e6 / r["completed_requests"] for r in rows),
        "rss": middle("server_process_high_water_rss_bytes") / 2**20,
        "headers": middle("response_header_bytes"),
        "reuse": 100 * middle("upstream_reuse_including_warmup"),
        "origin": 100 * max(max(r["origin_cpu_seconds"]) / (2 * r["elapsed_seconds"]) for r in rows),
        "load": 100 * max(c["client_cpu_seconds"] / c["elapsed_seconds"] for r in rows for c in r["clients"]),
        "skew": max(map(origin_skew, rows)),
    }


def delta(paced, app):
    # Ratios of medians match the published table. Also count paired
    # threshold excursions in the same rotation to expose noise.
    left, right = stats(paced), stats(app)
    pairs = list(zip(paced, app))
    return {
        "rps": 100 * (left["rps"] / right["rps"] - 1),
        "p99": 100 * (left["p99"] / right["p99"] - 1),
        "slow": sum(a["requests_per_second"] < 0.95 * b["requests_per_second"] for a, b in pairs),
        "tail": sum(a["p99_us"] > 1.10 * b["p99_us"] for a, b in pairs),
    }


def explorer(raw, focused=False):
    """Embed only verified aggregates, so the file works without a server or a network."""
    groups = []
    for name, spec in cases(focused):
        scenario, peers, size, connections, workers, rate = spec
        case = raw["cases"][name]
        validate_case(case, spec)
        mode = "scheduled" if rate else "buffering" if peers == BUFFERS else scenario
        for n in workers:
            series = {}
            for peer in peers:
                rows = [r for r in case["trials"] if r["workers"] == n and r["backend"] == peer]
                t = stats(rows)
                series[peer] = {key: round(value, 6) for key, value in t.items()}
                series[peer]["p99min"] = min(r["p99_us"] for r in rows)
                series[peer]["p99max"] = max(r["p99_us"] for r in rows)
            groups.append(dict(mode=mode, size=size, connections=connections, workers=n, rate=rate, series=series))
    template = (ROOT / "benchmarks/gateway_profiles/matrix.html").read_text(encoding="utf-8")
    require(template.count("{{MEASUREMENTS}}") == 1, "missing chart data slot")
    data = json.dumps(groups, separators=(",", ":"), allow_nan=False).replace("<", "\\u003c")
    platform = raw["environment"]["platform"]
    arch = "x86_64" if "x86_64" in platform else "ARM64" if "aarch64" in platform else ""
    title = "四组等价选站" if focused else "完整矩阵"
    return template.replace("{{PLATFORM}}", f"Linux {arch} · {title}").replace("{{MEASUREMENTS}}", data)


def render_preflight(samples, focused=False):
    require(set(samples) == set(dict(preflight(focused))), "incomplete preflight")
    lines = ["", "## Origin and client headroom", "",
             f"These {len(samples) * 3} preflight trials ran for 3 s with four front-end workers and 256 connections. "
             "They are excluded from the main results. Utilization refers to the busiest origin and load process.",
             "", "| Body B | Front end | Origin % | Client % |", "|--:|:--|--:|--:|"]
    for name, expected in preflight(focused):
        case = samples[name]
        validate_case(case, expected, 1, 3)
        for row in case["trials"]:
            t = stats([row])
            lines.append(f"| {row['payload_bytes']:,} | `{row['backend']}` | {t['origin']:.1f} | {t['load']:.1f} |")
    return lines


def render_rechecks(raw, flagged):
    require(set(raw["rechecks"]) == set(dict(rechecks(flagged))), "review set differs from flagged runs")
    if not flagged:
        return []
    total = sum(len(case["trials"]) for case in raw["rechecks"].values())
    lines = ["", "## Paired follow-up", "",
             f"These {total} extra trials use the same binaries, workload and CPU layout. Each flagged comparison "
             "ran six more times, alternating which executable ran first. Rates and p99 show the ratio of the "
             "two medians as above. The final two counts are per pair. Original results remain unchanged.", "",
             "| Body B | Connections | Target req/s | Workers | Backend | Δ req/s | Δ p99 | Δ CPU/req | "
             "Throughput < −5% | p99 > +10% |",
             "|--:|--:|--:|--:|:--|--:|--:|--:|--:|--:|"]
    for name, expected in rechecks(flagged):
        _, (paced, app), size, connections, workers, rate = expected
        case = raw["rechecks"][name]
        validate_case(case, expected, REPEATS)
        a, b = ([t for t in case["trials"] if t["backend"] == key] for key in (paced, app))
        d = delta(a, b)
        cpu = 100 * (stats(a)["cpu"] / stats(b)["cpu"] - 1)
        lines.append(f"| {size:,} | {connections} | {rate or 'closed'} | {workers[0]} | "
                     f"`{paced.removeprefix('paced-')}` | {d['rps']:+.2f}% | {d['p99']:+.2f}% | "
                     f"{cpu:+.2f}% | {d['slow']}/{REPEATS} | {d['tail']}/{REPEATS} |")
    return lines


def render(raw, focused=False):
    require(raw["schema"] == 1 and set(raw["cases"]) == set(dict(cases(focused))), "matrix cases differ")
    env = raw["environment"]
    require(all(re.fullmatch(r"[a-f0-9]{64}", env["binary_sha256"][name])
                for name in ("pace", "load", "paced", "pingora", "nginx")), "missing binary hashes")
    require(env["platform"].startswith("Linux-") and env["compiler"] and "nginx/" in env["nginx"],
            "missing runtime versions")
    required_sources = SOURCES | {"xmake.lua", "src/http1/http1.cpp"} if focused else SOURCES
    require(required_sources <= env["source_sha256"].keys() and all(
        re.fullmatch("[a-f0-9]{64}", value) for value in [env["runner_sha256"], *env["source_sha256"].values()]),
        "missing source or runner hashes")
    tables, comparisons, reviews, limits = [], [], [], []
    requests = trials = 0
    max_origin = max_load = max_skew = 0
    for name, expected in cases(focused):
        case = raw["cases"][name]
        validate_case(case, expected)
        scenario, names, size, connections, workers, rate = expected
        requests += sum(r["completed_requests"] for r in case["trials"])
        trials += len(case["trials"])
        label = f"{size:,} B, {connections} connections"
        if rate:
            title = f"Host routing, {rate:,} scheduled requests/s, {label}"
        elif names == BUFFERS:
            title = "nginx response buffering, " + label
        else:
            title = ("Host routing" if scenario == "proxy_site" else "Fixed route") + ", " + label
        tables += ["", "## " + title, "",
                   "| Workers | Front end | Req/s | Range | p50 µs | p95 µs | p99 µs | CPU µs/req | RSS MiB | "
                   "Headers B | Reuse % | Origin % | Client % |",
                   "|--:|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|"]
        for n in workers:
            groups = {b: [r for r in case["trials"] if r["workers"] == n and r["backend"] == b] for b in names}
            for backend, rows in groups.items():
                t = stats(rows)
                max_load = max(max_load, t["load"])
                max_origin = max(max_origin, t["origin"])
                max_skew = max(max_skew, t["skew"])
                tables.append(f"| {n} | `{backend}` | {t['rps']:,.0f} | {t['min']:,.0f}–{t['max']:,.0f} | "
                              f"{t['p50']:.0f} | {t['p95']:.0f} | {t['p99']:.0f} | {t['cpu']:.2f} | "
                              f"{t['rss']:.2f} | {t['headers']:.1f} | {t['reuse']:.5f} | "
                              f"{t['origin']:.1f} | {t['load']:.1f} |")
                if t["origin"] >= 90 or t["load"] >= 90:
                    limits.append(f"- `{name}`, {n} workers, `{backend}` reached {t['origin']:.1f}% origin "
                                  f"or {t['load']:.1f}% client utilization.")
            if names != SITE:
                continue
            for backend in ("epoll", "io_uring"):
                d = delta(groups["paced-" + backend], groups["app-" + backend])
                check = d["rps"] < -5 or d["p99"] > 10
                comparisons.append(f"| {size:,} | {connections} | {rate or 'closed'} | {n} | `{backend}` | "
                                   f"{d['rps']:+.2f}% | {d['p99']:+.2f}% | {d['slow']}/5 | {d['tail']}/5 | "
                                   f"{'review' if check else ''} |")
                if check:
                    reviews.append((name, n, backend))
    require(trials == (80 if focused else 680), "incorrect number of measurements")
    topic = "Four Host routing workloads" if focused else "Full routing matrix"
    header = [
        f"# Linux HTTP/1.1 proxy measurements · {topic}", "",
        f"Measured on `{env['platform']}`. See [builds, limitations and scope](README.md).", "",
        f"All {trials} trials verified {requests:,} measured responses. There were zero recorded errors. "
        f"The largest deviation of either origin from a 50% request share was {max_skew:.4f} percentage points.",
        "",
        "Each row shows the median of five 30 s trials and the minimum and maximum throughput. "
        "Percentiles use the merged client histogram for each trial. CPU is front-end CPU time per measured request. "
        "RSS sums process high-water marks, so it can count shared pages more than once. Headers are the mean "
        "response head size in bytes per measured response. Reuse counts origin requests served on an existing "
        "connection, including warmup. See [methodology and interpretation](README.md).",
        "",
        f"Origin % is the busiest two-vCPU origin process across the five trials (overall maximum {max_origin:.1f}%). "
        f"Client % is the busiest single-vCPU load process (overall maximum {max_load:.1f}%).",
    ]
    if limits:
        header += ["", "Treat comparisons involving these groups cautiously. A client or origin reached at least 90%.",
                   "", *limits]
    header += render_preflight(raw["preflight"], focused)
    if focused:
        require(not raw.get("rechecks"), "unexpected rechecks for the focused comparison")
        return "\n".join([*header, *tables]) + "\n", []
    header += ["", "## Configuration overhead", "",
               "Changes are `paced` relative to the equivalent `http::app`, using ratios of medians. "
               "A negative throughput change or a positive p99 change is a regression. The two counts show how "
               "often the threshold was crossed in paired rounds. Fixed-rate rows mainly test latency.",
               "",
               f"{len(reviews)} of {len(comparisons)} comparisons cross the review threshold at the median. "
               "A flag calls for a repeat before attributing a difference to the implementation.",
               "",
               "| Body B | Connections | Target req/s | Workers | Backend | Δ req/s | Δ p99 | Throughput < −5% | "
               "p99 > +10% | Flag |", "|--:|--:|--:|--:|:--|--:|--:|--:|--:|:--|", *comparisons]
    if "rechecks" in raw:
        header += render_rechecks(raw, reviews)
    return "\n".join([*header, *tables]) + "\n", reviews


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--import-dir", type=Path, help="Directory created by benchmarks/run_paced_matrix.sh")
    parser.add_argument("--output", type=Path, default=RESULTS)
    parser.add_argument("--focused", action="store_true", help="Use only the four representative Host workloads")
    parser.add_argument("--repeat-bin", type=Path, help="Rerun flagged comparisons with the original Linux binaries")
    parser.add_argument("--check", action="store_true", help="Check committed trials against the rendered table")
    parser.add_argument("--html", type=Path, help="Also render a self-contained interactive comparison")
    args = parser.parse_args()
    if args.check and args.import_dir:
        parser.error("--check reads the committed archive. Omit --import-dir")
    if args.repeat_bin and not args.import_dir:
        parser.error("--repeat-bin requires the original --import-dir")
    if args.focused and args.repeat_bin:
        parser.error("--repeat-bin is for the full comparison with http::app")
    archive = args.output / ("focused.json.gz" if args.focused else "trials.json.gz")
    table = args.output / ("focused.md" if args.focused else "matrix.md")
    if args.import_dir:
        raw = read_runs(args.import_dir, args.focused)
    else:
        raw = json.loads(gzip.decompress(archive.read_bytes()))
    body, flagged = render(raw, args.focused)
    if args.import_dir and not args.focused:
        raw["rechecks"] = {}
        for name, expected in rechecks(flagged):
            if args.repeat_bin:
                repeat_case(args.import_dir, args.repeat_bin, name, expected)
            raw["rechecks"][name] = read_case(args.import_dir / f"{name}.json", raw, expected, REPEATS)
        body, flagged = render(raw)
    require(not flagged or "rechecks" in raw, "missing follow-up trials")
    if args.check:
        require(table.read_text(encoding="utf-8") == body, "stale matrix.md")
        if args.html:
            require(args.html.read_text(encoding="utf-8") == explorer(raw, args.focused), "stale comparison chart")
    else:
        args.output.mkdir(parents=True, exist_ok=True)
        if args.import_dir:
            archive.write_bytes(pack(raw))
        table.write_text(body, encoding="utf-8")
        if args.html:
            args.html.parent.mkdir(parents=True, exist_ok=True)
            args.html.write_text(explorer(raw, args.focused), encoding="utf-8")
    trials = sum(len(case["trials"]) for case in raw["cases"].values())
    print(f"Validated {trials} trials and {len(flagged) * REPEATS * 2} follow-up trials.")
    for item in flagged:
        print(*item)


if __name__ == "__main__":
    main()
