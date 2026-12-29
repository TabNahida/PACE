#!/usr/bin/env python3
"""Check PACE libraries, examples and benchmarks for libssl dependencies."""

import argparse
from pathlib import Path
import re
import subprocess
import sys


SSL_SYMBOL = re.compile(r"\b_?(?:SSL_[A-Za-z0-9_]+|TLS_(?:client_|server_)?method|"
                        r"DTLS_[A-Za-z0-9_]+|BIO_(?:new_ssl[A-Za-z0-9_]*|f_ssl)|OPENSSL_init_ssl)\b")
SSL_LIBRARY = re.compile(r"\blibssl(?:\.\w+|[-.]\d)[\w.-]*\b", re.IGNORECASE)


def output(*args):
    return subprocess.run(args, check=True, text=True, stdout=subprocess.PIPE).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    args = parser.parse_args()
    examples = {path.stem for path in (Path(__file__).resolve().parents[1] / "examples").glob("*.cpp")}
    examples.update({"chapter19_gateway", "webrtc_signaling"})
    libraries, executables = set(), set()
    for path in args.build_dir.rglob("*"):
        if not path.is_file():
            continue
        name = path.name
        if name.startswith("libpace_") and path.suffix in {".a", ".so", ".dylib"}:
            libraries.add(path)
        elif name in examples or re.fullmatch(r"pace_(?:bench|\w+_bench)", name):
            executables.add(path)
    if not libraries or not executables:
        parser.error("expected built PACE libraries and examples")
    failures = []
    for path in sorted(libraries | executables):
        symbols = output("nm", "-g", str(path))
        links = ""
        if path.suffix != ".a":
            links = output("otool", "-L", str(path)) if sys.platform == "darwin" else output("objdump", "-p", str(path))
        if SSL_SYMBOL.search(symbols) or SSL_LIBRARY.search(links):
            failures.append(path)
    for path in failures:
        print(f"{path} links libssl", file=sys.stderr)
    if failures:
        return 1
    print(f"Checked {len(libraries)} PACE libraries and {len(executables)} executables")
    return 0


if __name__ == "__main__":
    sys.exit(main())
