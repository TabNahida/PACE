"""Validate the paced comparison files and print per-configuration medians."""
from collections import defaultdict
import json
from pathlib import Path
from statistics import median
import sys


def report(path):
    data = json.loads(path.read_text())
    cases = defaultdict(list)
    for row in data["trials"]:
        clients = row["clients"]
        if not (len(clients) == 2 and all(c["validated"] and c["elapsed_seconds"] >= data["seconds"] for c in clients)
                and row["requests"] == sum(c["completed_requests"] for c in clients)
                and sum(row["origin_counts"]) == row["requests"] + 200 * row["connections"]
                and min(row["origin_counts"]) > 0):
            raise ValueError(f"Invalid {row['name']} trial {row['trial']}")
        if row["name"].endswith(("-metrics", "-log")):
            scrape = row["scrape"]
            if scrape['paced_requests_total{site="localhost",status="2xx"}'] != sum(row["origin_counts"]):
                raise ValueError("site counts do not match origins")
            if row["name"].endswith("-log"):
                accounted = scrape["written"] + scrape["paced_access_log_dropped_total"]
                if accounted != sum(row["origin_counts"]) + 1:
                    raise ValueError("access log counts do not include all requests and Host probe")
        cases[row["workers"], row["connections"], row["name"]].append(row)
    print(path.name, "trials", len(data["trials"]))
    print("workers x connections | variant | median req/s | CPU µs/req | max client CPU | ring stats or log losses")
    for (workers, connections, name), rows in cases.items():
        rate = median(t["rps"] for t in rows)
        cpu = median(t["cpu_us"] for t in rows)
        load = max(c["client_cpu_seconds"] / c["elapsed_seconds"] for t in rows for c in t["clients"])
        print(f"{workers}x{connections} {name:14} {rate:8,.0f} {cpu:6.2f} {load:6.1%}", end=" ")
        if name == "profile":
            rings = [ring for t in rows for ring in t["rings"]]
            batches, submits, waits, empty = map(sum, zip(*rings))
            print(f"{submits/batches:.2f} SQEs/batch {empty/waits:.2%} empty")
        elif name.endswith("-log"):
            written = sum(t["scrape"]["written"] for t in rows)
            lost = sum(t["scrape"]["paced_access_log_dropped_total"] for t in rows)
            failures = sum(t["scrape"]["paced_access_log_write_failures_total"] for t in rows)
            print(f"written {written} dropped {lost} failed {failures}")
        else:
            print()


if __name__ == "__main__":
    for filename in sys.argv[1:] or ["explore.json", "explore2.json", "explore3.json", "paired.json",
                                    "check.json", "overhead.json", "logging.json"]:
        report(Path(__file__).resolve().parent / filename)
