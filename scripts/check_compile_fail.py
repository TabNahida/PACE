#!/usr/bin/env python3
"""Check that misused customization points fail to compile with PACE's own message.

Every tests/compile_fail/*.cpp snippet misuses one customization point (a QUIC policy, a SOCKS authentication
method, an HTTP handler, ...) and names the diagnostic it expects in its header comments:

    // expect: QUIC congestion_control: needs a member std::uint64_t pacing_rate() const
    // errors: 1

Each snippet is compiled twice with -fsyntax-only against include/, with every PACE_HAS_* feature defined:

- as written, it must fail, every `expect:` text must appear in the compiler output, and the output must contain at
  most `errors:` errors (default 1): the readable message and nothing else;
- with -DPACE_FIXED, which repairs the misuse, it must compile, so the snippet fails only for the reason it tests.

Works with GCC and Clang (`--cxx g++`, `--cxx clang++`). The headers are all the snippets need, so no build or
package is required. Exit status 1 on any failure.
"""

import argparse
import concurrent.futures
import os
import pathlib
import re
import shlex
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
FEATURES = [
    "CRYPTO", "TLS", "DNS", "DNS_ENCRYPTED", "DOH", "DOQ", "QUIC", "PROXY", "HTTP1", "HTTP2", "HTTP3",
    "HTTP_CLIENT", "WEBSOCKET",
]
ERROR = re.compile(r"(^|: )(fatal )?error( C\d+)?: ")


def expectations(source):
    expected, errors = [], 1
    for line in source.read_text(encoding="utf-8").splitlines():
        if match := re.match(r"\s*//\s*expect:\s*(.+?)\s*$", line):
            expected.append(match.group(1))
        elif match := re.match(r"\s*//\s*errors:\s*(\d+)\s*$", line):
            errors = int(match.group(1))
    return expected, errors


def compile_snippet(command, source, fixed):
    flags = ["-DPACE_FIXED"] if fixed else []
    result = subprocess.run(
        [*command, *flags, str(source)], capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    return result.returncode, result.stdout + result.stderr


def check(command, source):
    expected, allowed = expectations(source)
    problems = []
    if not expected:
        problems.append("no `// expect:` line")
    status, output = compile_snippet(command, source, fixed=False)
    errors = [line for line in output.splitlines() if ERROR.search(line)]
    if status == 0:
        problems.append("compiled, but must fail")
    else:
        for text in expected:
            if text not in output:
                problems.append(f"the output lacks: {text}")
        if len(errors) > allowed:
            problems.append(f"{len(errors)} errors, at most {allowed} expected")
    fixed_status, fixed_output = compile_snippet(command, source, fixed=True)
    if fixed_status != 0:
        problems.append("does not compile with -DPACE_FIXED:\n" + indent(fixed_output, 40))
    if problems and status != 0 and any("output lacks" in p or "errors," in p for p in problems):
        problems.append("compiler output:\n" + indent(output, 40))
    return source, problems


def indent(text, lines):
    kept = text.splitlines()[:lines]
    return "\n".join("        " + line for line in kept)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"), help="C++ compiler (default: $CXX or c++)")
    parser.add_argument("--flags", default="", help="extra compiler flags, shell-quoted")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 2)
    parser.add_argument("snippets", nargs="*", type=pathlib.Path, help="snippets to check (default: all)")
    args = parser.parse_args()

    command = [
        *shlex.split(args.cxx), "-std=c++20", "-fsyntax-only", "-I", str(ROOT / "include"),
        *[f"-DPACE_HAS_{feature}" for feature in FEATURES], *shlex.split(args.flags),
    ]
    snippets = args.snippets or sorted((ROOT / "tests" / "compile_fail").glob("*.cpp"))
    failures = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for source, problems in pool.map(lambda snippet: check(command, snippet), snippets):
            name = os.path.relpath(source, ROOT)
            if problems:
                failures += 1
                print(f"FAIL {name}")
                for problem in problems:
                    print(f"    {problem}")
            else:
                print(f"ok   {name}")
    print(f"{len(snippets)} snippets, {failures} failed ({args.cxx})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
