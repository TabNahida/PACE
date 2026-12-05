#!/usr/bin/env python3
"""Alternate two pace_components binaries over the same components; one JSON line per run."""
import json, subprocess, sys
rounds = int(sys.argv[1]); components = sys.argv[2].split(","); builds = [arg.split("=", 1) for arg in sys.argv[3:]]
for trial in range(1, rounds + 1):
    order = builds if trial % 2 else builds[::-1]
    for component in components:
        for name, binary in order:
            out = subprocess.run([binary, "--component", component, "--iterations", "100000", "--warmup", "5000",
                                  "--depth", "4", "--batch", "256", "--trial", str(trial)],
                                 check=True, capture_output=True, text=True).stdout
            record = json.loads(out)
            print(json.dumps({"build": name, **record}), flush=True)
