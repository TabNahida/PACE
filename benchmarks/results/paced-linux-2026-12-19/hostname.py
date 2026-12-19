"""Compare two paced executables built with only src/http/url.hpp changed."""
import argparse
from pathlib import Path
import json
import sys

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
import run_gateway_benchmarks as bench


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "pace", "load", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    bench.add_affinity_arguments(parser)
    args = parser.parse_args()
    args.connections = 32
    args.warmup = 200
    args.iterations = 1  # The timed phase overrides the iteration count.
    args.seconds = 3
    args.bytes = 4096
    args.timeout = 30
    result = {
        "binary_sha256": {name: bench.digest(getattr(args, name)) for name in ("before", "after", "pace", "load")},
        "sources": {name: bench.digest(ROOT / name) for name in (
            "apps/paced/main.cpp", "src/http/url.hpp", "scripts/run_gateway_benchmarks.py")},
        "before_url_header": "4e1653e82be7cf5743bda26916ad67d9c8da9e0d:src/http/url.hpp",
        "seconds": args.seconds, "warmup": args.warmup, "trials": [],
    }
    if result["binary_sha256"]["before"] == result["binary_sha256"]["after"]:
        raise ValueError("identical executables, force a rebuild of both variants")
    for pair in range(5):
        for name in (("after", "before") if pair % 2 else ("before", "after")):
            args.paced = str(getattr(args, name).resolve())
            row = bench.run_trial(args, "paced-epoll", "proxy_site", 1)
            row.update(trial=pair + 1, variant=name)
            result["trials"].append(row)
            print(f'{pair + 1} {name}: {row["requests_per_second"]:.0f} req/s, p99 {row["p99_us"]:.1f} us', flush=True)
    args.output.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
