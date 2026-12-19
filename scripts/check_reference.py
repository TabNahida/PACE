#!/usr/bin/env python3
"""Check that the API reference covers every public header and every exported name.

Public headers are the files under include/pace/ except implementation headers: those in a `detail/` directory and
those named `*_impl.hpp`. A header is covered when the code of a reference page (docs/reference/**/*.md, English
pages; the Chinese twins mirror them) names its path below include/pace/, as in `<pace/net/tcp.hpp>` or
`net/tcp.hpp`.

Exported names are the names in modules/exports.json, which the named modules export. A name such as
`pace::quic::cc::cubic` is covered when the code of a reference page (inline code spans and fenced blocks) contains
it with at least one qualifier (`cc::cubic`, `quic::cc::cubic` or `pace::quic::cc::cubic`), or when a page of its
module's own reference section shows the bare `cubic` in code.

scripts/reference_allowlist.txt lists names (or headers) that are deliberately not documented, one per line with
the reason after `#`; an allowlist entry that is no longer needed is an error too, so the list cannot go stale.

Exit status 1 on any failure.
"""

import argparse
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
REFERENCE = ROOT / "docs" / "reference"
ALLOWLIST = ROOT / "scripts" / "reference_allowlist.txt"
# The reference section of each module, relative to docs/reference/.
SECTIONS = {
    "p2p": ["p2p"], "webrtc": ["webrtc"],
    "runtime": ["runtime"], "net": ["net"], "http": ["http"], "http1": ["http1"], "http2": ["http2"],
    "http3": ["http3"], "http_client": ["http"], "gateway": ["gateway", "http"], "tls": ["tls"], "crypto": ["crypto"],
    "dns": ["dns"], "quic": ["quic"], "proxy": ["proxy"], "websocket": ["websocket"], "webtransport": ["webtransport"],
}
FENCE = re.compile(r"^(`{3,}|~{3,})[^\n]*\n(.*?)^\1[ \t]*$", re.M | re.S)
SPAN = re.compile(r"(`+)(.+?)\1", re.S)


def public_headers():
    headers = []
    for path in sorted((ROOT / "include" / "pace").rglob("*.hpp")):
        relative = path.relative_to(ROOT / "include")
        if "detail" in relative.parts[:-1] or path.name.endswith("_impl.hpp"):
            continue
        headers.append(relative.as_posix())
    return headers


def reference_pages():
    return [page for page in sorted(REFERENCE.rglob("*.md")) if not page.name.endswith(".zh.md")]


def code_of(text):
    """The text of the fenced blocks and inline code spans of a Markdown page."""
    parts = [match.group(2) for match in FENCE.finditer(text)]
    prose = FENCE.sub("", text)
    parts += [match.group(2) for match in SPAN.finditer(prose)]
    return "\n".join(parts)


def contains(code, token):
    return re.search(r"(?<![\w:])" + re.escape(token) + r"(?!\w)", code) is not None


def load_allowlist():
    entries = {}
    if not ALLOWLIST.exists():
        return entries, []
    problems = []
    for number, line in enumerate(ALLOWLIST.read_text(encoding="utf-8").splitlines(), 1):
        entry, _, reason = line.partition("#")
        entry = entry.strip()
        if not entry:
            continue
        if not reason.strip():
            problems.append(f"{ALLOWLIST.relative_to(ROOT)}:{number}: {entry} needs a reason after #")
        entries[entry] = number
    return entries, problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-v", "--verbose", action="store_true", help="list where each name is documented")
    args = parser.parse_args()

    pages = {page: page.read_text(encoding="utf-8") for page in reference_pages()}
    code = {page: code_of(text) for page, text in pages.items()}
    allowed, problems = load_allowlist()
    used = set()

    headers = public_headers()
    for header in headers:
        below = header.removeprefix("pace/")
        if any(re.search(r"(?<![\w/.])(?:pace/)?" + re.escape(below) + r"\b", text) for text in code.values()):
            continue
        if header in allowed:
            used.add(header)
            continue
        problems.append(f"include/{header}: no reference page names it")

    modules = json.loads((ROOT / "modules" / "exports.json").read_text(encoding="utf-8"))["modules"]
    names = 0
    for module, description in modules.items():
        section = [REFERENCE / directory for directory in SECTIONS.get(module, [])]
        for export in description["exports"]:
            name = export["name"]
            names += 1
            parts = name.split("::")
            bare = parts[-1]
            qualified = ["::".join(parts[start:]) for start in range(len(parts) - 1)]
            where = [page for page, text in code.items() if any(contains(text, form) for form in qualified)]
            if not where:
                where = [page for page, text in code.items()
                         if any(page.is_relative_to(directory) for directory in section) and contains(text, bare)]
            if where:
                if args.verbose:
                    print(f"{name}: {', '.join(str(page.relative_to(REFERENCE)) for page in where[:3])}")
                continue
            if name in allowed:
                used.add(name)
                continue
            problems.append(f"{name} ({module}): no reference page shows it")

    for entry, number in sorted(allowed.items(), key=lambda item: item[1]):
        if entry not in used:
            problems.append(f"{ALLOWLIST.relative_to(ROOT)}:{number}: {entry} is documented or no longer public; "
                            "remove it")
    for problem in problems:
        print(problem)
    print(f"{len(headers)} public headers, {names} exported names, {len(pages)} reference pages, "
          f"{len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
