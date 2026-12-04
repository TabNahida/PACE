#!/usr/bin/env python3
"""Check that the version in xmake.lua and the macros in include/pace/version.hpp agree.

    python3 scripts/check_version.py

A release changes `set_version` in xmake.lua and the PACE_VERSION_* macros together. This script fails when
they name different versions, or when PACE_VERSION_STRING does not match the major, minor, patch and
pre-release macros. Exit status is 1 on any mismatch.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XMAKE = ROOT / "xmake.lua"
HEADER = ROOT / "include" / "pace" / "version.hpp"
# Semantic versioning without build metadata: MAJOR.MINOR.PATCH[-PRERELEASE].
VERSION = re.compile(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?$")
# Each component must fit the three decimal digits PACE_VERSION_NUMBER gives it.
LIMIT = 1000


def xmake_version():
    match = re.search(r'^\s*set_version\(\s*"([^"]+)"', XMAKE.read_text(), re.MULTILINE)
    if not match:
        raise ValueError(f"{XMAKE.name}: no set_version(\"...\")")
    return match.group(1)


def header_macros():
    macros = {}
    for name, value in re.findall(r"^\s*#\s*define\s+PACE_VERSION_(\w+)\s+(.+?)\s*(?://.*)?$", HEADER.read_text(),
                                  re.MULTILINE):
        macros[name] = value
    return macros


def check():
    errors = []
    declared = xmake_version()
    match = VERSION.match(declared)
    if not match:
        return [f"xmake.lua: set_version(\"{declared}\") is not MAJOR.MINOR.PATCH[-PRERELEASE]"]
    major, minor, patch = (int(part) for part in match.group(1, 2, 3))
    prerelease = match.group(4) or ""
    if minor >= LIMIT or patch >= LIMIT:
        errors.append(f"xmake.lua: {declared} has a minor or patch number of {LIMIT} or more")

    macros = header_macros()
    expected = {
        "MAJOR": str(major),
        "MINOR": str(minor),
        "PATCH": str(patch),
        "PRERELEASE": f'"{prerelease}"',
        "STRING": f'"{declared}"',
        "NUMBER": "(PACE_VERSION_MAJOR * 1000000 + PACE_VERSION_MINOR * 1000 + PACE_VERSION_PATCH)",
    }
    for name, value in expected.items():
        actual = macros.get(name)
        if actual is None:
            errors.append(f"{HEADER.relative_to(ROOT).as_posix()}: PACE_VERSION_{name} is not defined")
        elif actual != value:
            errors.append(f"{HEADER.relative_to(ROOT).as_posix()}: PACE_VERSION_{name} is {actual}, "
                          f"expected {value} for xmake.lua's {declared}")
    return errors


def main():
    try:
        errors = check()
    except (OSError, ValueError) as error:
        errors = [str(error)]
    for error in errors:
        print(error, file=sys.stderr)
    if not errors:
        print(f"Version {xmake_version()}: xmake.lua and include/pace/version.hpp agree")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
