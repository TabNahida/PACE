#!/usr/bin/env python3
"""Compare two scripts/run_baseline.py result directories suite by suite, as Markdown tables.

    python3 compare.py REFERENCE CANDIDATE [--archived DIR] [--gateway PAIRED.json]

REFERENCE is 0.6.1 measured in the same session as CANDIDATE; --archived adds the column of the original 0.6.1
baseline. Each cell is the median with the observed min–max, over the same samples run_baseline.py summarizes.
The verdict compares per-trial medians: "within noise" when the reference and candidate trial ranges overlap or
the medians differ by less than THRESHOLD percent, otherwise "better" or "worse". For http_close and
protocol_multiplex, which record many samples per trial, the verdict uses each trial's median of those samples.
--gateway summarizes a run_gateway_benchmarks.py file that measured the current gateway (epoll), the 0.6.1 gateway
(baseline) and nginx in one session.
"""

import argparse
import json
import statistics
from collections import defaultdict
from pathlib import Path

TRIAL_SUITES = {
    "runtime-hotpaths": ("p50_ns", "p99_ns"),
    "net-hotpaths": ("ns_per_operation",),
    "router": ("ns_per_operation",),
    "websocket": ("roundtrips_per_second", "p50_us", "p99_us"),
    "http-close": ("request_ms", "after_response_written_ms"),
    "protocol-multiplex": ("batch_ms",),
    "gateway-components": ("operations_per_second",),
    "quic-transport": ("goodput_mib_s", "rtt_p50_us", "rtt_p99_us", "peak_rss_kib"),
    "udp-throughput": ("mib_per_s",),
    "relay-throughput": ("mib_per_s",),
}
# Back-to-back runs of the same 0.6.1 binaries moved by up to this much; smaller changes are not called.
THRESHOLD = 3.0
HIGHER_IS_BETTER = ("per_second", "mib_s", "mib_per_s")
ORDER = ("components", "runtime-hotpaths", "net-hotpaths", "router", "inbox-allocations", "tcp-echo", "scaling",
         "websocket", "http-close", "protocol-multiplex", "gateway-components", "quic-transport", "udp-throughput",
         "relay-throughput")


def higher_is_better(metric):
    return any(metric.endswith(suffix) for suffix in HIGHER_IS_BETTER)


def load(directory):
    """{(suite, workload, metric): {trial: [values]}} for every measured value in one result directory."""
    data = defaultdict(lambda: defaultdict(list))
    raw = directory / "raw"
    for suite, metrics in TRIAL_SUITES.items():
        path = raw / f"{suite}.jsonl"
        if not path.is_file():
            continue
        for line in path.read_text().splitlines():
            entry = json.loads(line)
            for metric in metrics:
                if metric in entry["record"]:
                    data[suite, entry["workload"], metric][entry["trial"]].append(float(entry["record"][metric]))
    inbox = raw / "inbox-allocations.json"
    if inbox.is_file():
        record = json.loads(inbox.read_text())
        data["inbox-allocations", f"{record['rounds']} rounds", "reactor_allocations"][0].append(
            float(record["reactor_allocations"]))
    if (directory / "components.json").is_file():
        for run in json.loads((directory / "components.json").read_text())["runs"]:
            data["components", run["component"], "ns_per_operation"][run["trial"]].append(run["ns_per_operation"])
    if (directory / "scaling.json").is_file():
        for run in json.loads((directory / "scaling.json").read_text())["runs"]:
            workload = f"{run['mode']} / {run['worker_count']} workers"
            for metric in ("requests_per_second", "p50_us", "p99_us"):
                data["scaling", workload, metric][run["trial"]].append(run[metric])
    if (directory / "tcp-echo" / "raw.jsonl").is_file():
        for line in (directory / "tcp-echo" / "raw.jsonl").read_text().splitlines():
            run = json.loads(line)
            for metric in ("requests_per_second", "p50_us", "p99_us"):
                data["tcp-echo", run["backend"], metric][run["trial"]].append(run[metric])
    return data


def stats(trials):
    values = [value for samples in trials.values() for value in samples]
    medians = [statistics.median(samples) for samples in trials.values()]
    return statistics.median(values), min(values), max(values), min(medians), max(medians)


def number(value):
    if value >= 1000:
        return f"{value:,.0f}"
    if value >= 100:
        return f"{value:.1f}"
    if value >= 10:
        return f"{value:.2f}"
    return f"{value:.3f}"


def cell(summary):
    median, low, high = summary[:3]
    return f"{number(median)} ({number(low)}–{number(high)})"


def verdict(metric, reference, candidate):
    change = (candidate[0] - reference[0]) / reference[0] * 100 if reference[0] else 0.0
    if reference[3] <= candidate[4] and candidate[3] <= reference[4]:
        word = "within noise"
    elif abs(change) < THRESHOLD:
        word = f"within noise (<{THRESHOLD:g}%)"
    else:
        better = (candidate[0] > reference[0]) == higher_is_better(metric)
        word = "**better**" if better else "**worse**"
    return f"{change:+.1f}%", word


def tables(reference, candidate, archived):
    lines = []
    keys = list(dict.fromkeys([*reference, *candidate]))
    keys.sort(key=lambda key: ORDER.index(key[0]) if key[0] in ORDER else len(ORDER))
    current = None
    for key in keys:
        suite, workload, metric = key
        if suite != current:
            current = suite
            lines += ["", f"### {suite}", ""]
            header = "| Workload | Metric | 0.6.1, same session | 1.0.0-rc.1 | Change | Verdict |"
            rule = "|:--|:--|--:|--:|--:|:--|"
            if archived is not None:
                header += " 0.6.1, archived baseline |"
                rule += "--:|"
            lines += [header, rule]
        ref = stats(reference[key]) if key in reference else None
        cand = stats(candidate[key]) if key in candidate else None
        change, word = verdict(metric, ref, cand) if ref and cand else ("", "not comparable")
        row = (f"| {workload} | {metric} | {cell(ref) if ref else 'n/a'} | {cell(cand) if cand else 'n/a'} | "
               f"{change} | {word} |")
        if archived is not None:
            row += f" {cell(stats(archived[key])) if key in archived else 'n/a'} |"
        lines.append(row)
    return lines


def gateway(path, version="1.0.0-rc.1"):
    result = json.loads(Path(path).read_text())
    groups = defaultdict(list)
    for trial in result["trials"]:
        groups[trial["scenario"], trial["workers"], trial["backend"]].append(trial)
    backends = [name for name in ("baseline", "epoll", "io_uring", "nginx")
                if any(key[2] == name for key in groups)]
    names = {"baseline": "0.6.1 epoll", "epoll": f"{version} epoll", "io_uring": f"{version} io_uring",
             "nginx": "nginx"}
    lines = ["", "| Scenario | Workers | " + " | ".join(f"{names[b]} req/s" for b in backends)
             + (" | rc.1 vs 0.6.1 | " if "baseline" in backends else " | ") + " | ".join(f"{names[b]} CPU µs/req" for b in backends if b != "nginx") + " |",
             "|:--|--:|" + "--:|" * (len(backends) + ("baseline" in backends) + len([b for b in backends if b != "nginx"]))]
    for scenario in ("static", "static_cached", "proxy", "proxy_cached"):
        for workers in sorted({key[1] for key in groups}):
            if (scenario, workers, backends[0]) not in groups:
                continue
            row = [scenario, str(workers)]
            medians = {}
            for backend in backends:
                rates = [trial["requests_per_second"] for trial in groups[scenario, workers, backend]]
                medians[backend] = statistics.median(rates)
                row.append(f"{medians[backend]:,.0f} ({min(rates):,.0f}–{max(rates):,.0f})")
            if "baseline" in medians and "epoll" in medians:
                row.append(f"{(medians['epoll'] - medians['baseline']) / medians['baseline'] * 100:+.1f}%")
            for backend in backends:
                if backend == "nginx":
                    continue
                cpu = [trial["server_cpu_seconds"] / trial["completed_requests"] * 1e6
                       for trial in groups[scenario, workers, backend]]
                row.append(f"{statistics.median(cpu):.1f}")
            lines.append("| " + " | ".join(row) + " |")
    return lines


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("reference", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--archived", type=Path)
    parser.add_argument("--gateway", type=Path, help="run_gateway_benchmarks.py output to summarize")
    parser.add_argument("--gateway-version", default="1.0.0-rc.1", help="version of the gateway's epoll/io_uring rows")
    args = parser.parse_args()
    lines = tables(load(args.reference), load(args.candidate), load(args.archived) if args.archived else None)
    if args.gateway:
        lines += ["", "### http-gateway", *gateway(args.gateway, args.gateway_version)]
    print("\n".join(lines).strip())


if __name__ == "__main__":
    main()
