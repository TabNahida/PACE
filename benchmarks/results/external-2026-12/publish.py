#!/usr/bin/env python3
"""Publish a fetched campaign, retaining failed attempts and selecting entire case reruns."""
import argparse
import json
from pathlib import Path
import re
import shutil

from run import save_summary


def ledger(directory):
    return [json.loads(line) for line in (directory / "trials.jsonl").read_text().splitlines()]


def select_attempts(raw, suite):
    initial = raw / "initial" / suite
    initial.parent.mkdir(exist_ok=True)
    (raw / suite).rename(initial)
    selected = raw / suite
    selected.mkdir()
    original = ledger(initial)
    cases = dict.fromkeys("-".join(map(str, row["case"])) for row in original)
    manifests, rows = {}, []
    for case in cases:
        retry = raw / "retries" / suite / case
        if retry.exists():
            attempt = ledger(retry)
            if not attempt or any("-".join(map(str, row["case"])) != case for row in attempt):
                raise ValueError(f"wrong or empty retry ledger for {case}")
            directory = retry
            manifests[case] = f"manifest-{case}.json"
            shutil.copyfile(retry / "manifest.json", selected / manifests[case])
        else:
            directory = initial
            attempt = [row for row in original if "-".join(map(str, row["case"])) == case]
            filename = "manifest.json" if suite != "http" else f"manifest-{attempt[0]['case'][0]}.json"
            manifests[case] = f"../initial/{suite}/{filename}"
        shutil.copytree(directory / case, selected / case)
        rows.extend(attempt)
    (selected / "manifest.json").write_text(json.dumps({"case_manifests": manifests}, indent=2) + "\n")
    (selected / "trials.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
    save_summary(selected, rows)
    # The fetched input still contains the entire retry. Its trial outputs,
    # manifest and ledger are now in the published suite's normal layout.
    shutil.rmtree(raw / "retries" / suite)


def publish(source, destination):
    shutil.copytree(source, destination)
    retries = destination / "retries"
    if retries.is_dir():
        for path in sorted(retries.iterdir()):
            select_attempts(destination, path.name)
        retries.rmdir()
    for path in destination.rglob("*"):
        if not path.is_file():
            continue
        original = path.read_text()
        text = re.sub(r"/home/[^/]+/pace-bench/(?:compare|tlsaws)(?=/|\b)", "$ROOT", original)
        text = re.sub(r"(?:\$ROOT/build/(?:results(?:/retries/[\w-]+)?|tmp)|/tmp)/"
                      r"(?:run-|pace-gateway-bench-)[\w-]+", "$RUN", text)
        text = "\n".join(line.rstrip() for line in text.splitlines()).rstrip("\n")
        if text:
            text += "\n"
        if original != text:
            path.write_text(text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fetched", type=Path)
    parser.add_argument("destination", type=Path, help="new raw output directory")
    args = parser.parse_args()
    publish(args.fetched, args.destination)
