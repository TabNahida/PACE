"""Recheck this report's workload, then print medians of the per-trial measurements."""
import json
import math
from pathlib import Path
from statistics import median
import sys


def summarize(path):
    data = json.loads(path.read_text())
    workload = data.get("workload", data)
    groups = {}
    total = 0
    skew = 0
    for row in data["trials"]:
        count = row["completed_requests"]
        a, b = row["origin_requests_including_warmup"]
        seconds = row["elapsed_seconds"]
        if not (row["validated"] and row["resource_measurement"]["valid"]
                and seconds >= workload["seconds"] and row["connections"] == 32
                and row["payload_bytes"] == 4096 and row["scenario"] == "proxy_site"
                and min(a, b) > 0 and a + b == count + row["connections"] * workload["warmup"]
                and math.isclose(count / seconds, row["requests_per_second"], rel_tol=1e-5)
                and 0 < row["p50_us"] <= row["p95_us"] <= row["p99_us"]):
            raise ValueError(f"invalid {path.name}, {row['backend']} trial {row['trial']}")
        total += count
        skew = max(skew, abs(a - b))
        label = row.get("variant", row["backend"])
        groups.setdefault((row["workers"], label), []).append(row)
    print(f"{path.name}: {total:,} measured requests, largest origin count difference {skew}")
    for (workers, label), rows in groups.items():
        if sorted(r["trial"] for r in rows) != [1, 2, 3, 4, 5]:
            raise ValueError(f"incomplete series for {label}")
        rates = [r["requests_per_second"] for r in rows]
        latency = [median(r[key] for r in rows) for key in ("p50_us", "p95_us", "p99_us")]
        cpu = median(1e6 * r["server_cpu_seconds"] / r["completed_requests"] for r in rows)
        rss = max(r["server_process_high_water_rss_bytes"] for r in rows) / 2**20
        client = median(r["client_cpu_seconds"] / r["elapsed_seconds"] for r in rows)
        print(f"| {workers} | {label} | {median(rates):,.0f} | {min(rates):,.0f}–{max(rates):,.0f} | "
              f"{latency[0]:.1f} | {latency[1]:.1f} | {latency[2]:.1f} | {cpu:.2f} | {rss:.1f} | {client:.1%} |")


if __name__ == "__main__":
    for name in sys.argv[1:] or ["single.json", "four.json", "hostname.json"]:
        summarize(Path(__file__).resolve().parent / name)
