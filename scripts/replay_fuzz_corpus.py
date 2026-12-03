#!/usr/bin/env python3
"""Run each standalone fuzz driver with its output attached to the CI log."""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PREFIX = "pace_fuzz_"
SUFFIX = ".exe" if os.name == "nt" else ""
TIMEOUT = 15
CDB = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)")) / "Windows Kits/10/Debuggers/x64/cdb.exe"


def dump_stacks(process, driver):
    """Print every thread's stack of a hung Windows driver before it is killed."""
    debugger = shutil.which("cdb") or (str(CDB) if CDB.is_file() else None)
    if os.name != "nt" or debugger is None:
        return
    print(f"Stacks of {driver.name} (pid {process.pid}):", flush=True)
    subprocess.run(
        [debugger, "-pv", "-p", str(process.pid), "-y", str(driver.parent), "-c", "~*kn 60; qd"],
        timeout=120,
        check=False,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    args = parser.parse_args()
    # xmake puts binaries under <platform>/<architecture>/<mode> in the build directory.
    drivers = sorted(
        path for path in args.build_dir.glob(f"*/*/*/{PREFIX}*{SUFFIX}")
        if path.is_file() and path.suffix == SUFFIX
    )
    if not drivers:
        sys.exit(f"no standalone fuzz drivers under {args.build_dir}")

    failures = []
    for driver in drivers:
        corpus = ROOT / "tests" / "fuzz" / "corpus" / driver.stem.removeprefix(PREFIX)
        print(f"Running {driver.name} with corpus {corpus.name}", flush=True)
        try:
            process = subprocess.Popen([str(driver.resolve()), str(corpus)], cwd=ROOT)
        except OSError as error:
            process = None
            reason = f"could not start: {error}"
        if process is not None:
            try:
                returncode = process.wait(timeout=TIMEOUT)
                if returncode == 0:
                    continue
                reason = f"exited with {returncode}"
            except subprocess.TimeoutExpired:
                reason = f"timed out after {TIMEOUT} s"
                try:
                    dump_stacks(process, driver)
                except (OSError, subprocess.TimeoutExpired) as error:
                    print(f"stack dump failed: {error}", file=sys.stderr, flush=True)
                process.kill()
                process.wait()
        failure = f"{driver.name} {reason}"
        print(failure, file=sys.stderr, flush=True)
        failures.append(failure)

    if failures:
        print(f"Failed replay drivers ({len(failures)}/{len(drivers)}):", *failures, sep="\n", file=sys.stderr)
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main())
