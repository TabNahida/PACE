#!/usr/bin/env python3
"""Alternate builds over the same command; one JSON line per run. Usage: paired.py ROUNDS NAME=BIN... -- ARGS..."""
import json, subprocess, sys
split = sys.argv.index("--")
rounds = int(sys.argv[1]); builds = [a.split("=", 1) for a in sys.argv[2:split]]; arguments = sys.argv[split + 1:]
for trial in range(1, rounds + 1):
    for name, binary in (builds if trial % 2 else builds[::-1]):
        out = subprocess.run([binary, *arguments], check=True, capture_output=True, text=True).stdout
        print(json.dumps({"build": name, "trial": trial, "arguments": arguments, "record": json.loads(out)}), flush=True)
