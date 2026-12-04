#!/usr/bin/env python3
"""Keep the C++ in the documentation compiling and in step with the tests.

Two checks:

- Tested snippets (always). A test source marks a region with `// [doc:NAME]` ... `// [doc:end]`; a Markdown page
  shows it as a ```cpp block right after an `<!-- snippet: NAME -->` line. The block must equal the region (both
  without their common indentation), every snippet a page names must exist, and every region must appear on each
  page that shows regions of the same test file. The tests compile and run the regions, so the pages cannot show code
  that no longer builds or works.
- Complete programs (with --compile). Every ```cpp block in docs/ and the README that includes a <pace/...> header and
  defines main() is compiled with -fsyntax-only against include/, with every PACE_HAS_* feature defined. Migration
  pages are skipped: they show old code on purpose.

Exit status 1 on any failure.
"""

import argparse
import concurrent.futures
import hashlib
import os
import pathlib
import re
import shlex
import subprocess
import sys
import tempfile
import textwrap

ROOT = pathlib.Path(__file__).resolve().parent.parent
FEATURES = [
    "CRYPTO", "TLS", "DNS", "DNS_ENCRYPTED", "DOH", "DOQ", "QUIC", "PROXY", "HTTP1", "HTTP2", "HTTP3",
    "HTTP_CLIENT", "WEBSOCKET",
]
REGION = re.compile(r"^[ \t]*// \[doc:([a-z0-9-]+)\][ \t]*\n(.*?)^[ \t]*// \[doc:end\][ \t]*$", re.M | re.S)
REFERENCE = re.compile(r"^<!-- snippet: ([a-z0-9-]+) -->\n+```cpp\n(.*?)^```", re.M | re.S)


def normalized(code):
    lines = [line.rstrip() for line in textwrap.dedent(code).strip("\n").splitlines()]
    return "\n".join(lines)


def markdown_pages():
    pages = sorted((ROOT / "docs").rglob("*.md"))
    return pages + [ROOT / "README.md", ROOT / "README.zh.md"]


def check_tested_snippets():
    regions = {}
    problems = []
    for source in sorted((ROOT / "tests").rglob("*.cpp")):
        for match in REGION.finditer(source.read_text(encoding="utf-8")):
            name = match.group(1)
            if name in regions:
                problems.append(f"{source.relative_to(ROOT)}: snippet {name} is also in {regions[name][0]}")
            regions[name] = (source.relative_to(ROOT), normalized(match.group(2)))
    shown = 0
    for page in markdown_pages():
        text = page.read_text(encoding="utf-8")
        names = set()
        for match in REFERENCE.finditer(text):
            name = match.group(1)
            line = text.count("\n", 0, match.start()) + 1
            where = f"{page.relative_to(ROOT)}:{line}"
            names.add(name)
            shown += 1
            if name not in regions:
                problems.append(f"{where}: no test marks snippet {name}")
            elif normalized(match.group(2)) != regions[name][1]:
                problems.append(f"{where}: snippet {name} differs from {regions[name][0]}")
        files = {regions[name][0] for name in names if name in regions}
        for name, (source, _) in regions.items():
            if source in files and name not in names:
                problems.append(f"{page.relative_to(ROOT)}: does not show snippet {name} of {source}")
    for problem in problems:
        print(problem)
    print(f"{len(regions)} tested snippets, {shown} shown in the docs, {len(problems)} problems")
    return not problems


def check_programs(cxx, flags, jobs):
    programs = []
    for page in markdown_pages():
        if "migration" in page.parts:
            continue
        text = page.read_text(encoding="utf-8")
        for match in re.finditer(r"```cpp\n(.*?)```", text, re.S):
            code = match.group(1)
            if "#include <pace/" in code and re.search(r"\bmain\(", code):
                line = text.count("\n", 0, match.start()) + 1
                programs.append((f"{page.relative_to(ROOT)}:{line}", code))
    command = [
        *shlex.split(cxx), "-std=c++20", "-fsyntax-only", "-I", str(ROOT / "include"),
        *[f"-DPACE_HAS_{feature}" for feature in FEATURES], *shlex.split(flags),
    ]
    with tempfile.TemporaryDirectory() as directory:
        def compile_program(entry):
            where, code = entry
            name = pathlib.Path(directory) / (hashlib.sha1(where.encode()).hexdigest()[:12] + ".cpp")
            name.write_text(code, encoding="utf-8")
            result = subprocess.run([*command, str(name)], capture_output=True, text=True, errors="replace")
            return where, result.returncode, result.stdout + result.stderr

        failures = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            for where, status, output in pool.map(compile_program, programs):
                if status:
                    failures += 1
                    print(f"{where}: does not compile")
                    for line in [line for line in output.splitlines() if "error" in line][:5]:
                        print(f"    {line}")
    print(f"{len(programs)} complete programs, {failures} failed ({cxx})")
    return failures == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compile", action="store_true", help="also compile every complete program in the docs")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"), help="C++ compiler (default: $CXX or c++)")
    parser.add_argument("--flags", default="", help="extra compiler flags, shell-quoted")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 2)
    args = parser.parse_args()
    ok = check_tested_snippets()
    if args.compile:
        ok = check_programs(args.cxx, args.flags, args.jobs) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
