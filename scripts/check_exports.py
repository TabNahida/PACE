#!/usr/bin/env python3
"""Check that every public name a PACE header declares is exported by a named module.

    python3 scripts/check_exports.py            # report problems, exit 1 if there are any
    python3 scripts/check_exports.py --list     # print every namespace-scope name found, with its file

The public API is what modules/exports.json exports (docs/explanation/api-design.md, "Compatibility"). A header
must declare more than that, and those extra names must be visibly internal. This script scans include/pace/**
for names declared at namespace scope (classes, structs, unions, enums, aliases, concepts, variables, functions,
namespace aliases and using-declarations) and fails when one is
  - neither exported by exports.json,
  - nor inside a `detail` namespace,
  - nor a `*_access` struct.
It also fails when exports.json names something no header declares. Not checked (fine by construction): macros,
members, specializations of `std` templates (`std::is_error_code_enum<…>`), deduction guides, operators found by
argument-dependent lookup, and explicit specializations of PACE templates.

The scanner is a small tokenizer, not a C++ parser: it skips comments, literals, preprocessor lines and every brace
block that is not a namespace body, and reads one declaration at a time between `;`/`{` at namespace scope. Pure
Python, no dependencies.
"""

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ROOT / "include"
SPEC = ROOT / "modules" / "exports.json"

TOKEN = re.compile(
    r"""
    (?P<raw>R"(?P<delim>[^(\s]{0,16})\(.*?\)(?P=delim)")
  | (?P<string>"(?:\\.|[^"\\\n])*")
  | (?P<char>'(?:\\.|[^'\\\n])+')
  | (?P<ident>[A-Za-z_]\w*)
  | (?P<number>\.?\d(?:[\w.']|[eEpP][+-])*)
  | (?P<punct>::|->|\.\.\.|<=>|[^\s\w])
    """,
    re.VERBOSE | re.DOTALL,
)
KEYWORDS_SKIPPED = {
    "inline", "constexpr", "consteval", "constinit", "static", "extern", "friend", "virtual", "explicit",
    "typename", "const", "volatile", "noexcept", "mutable", "thread_local", "auto", "decltype", "requires",
}


def strip(text):
    """Remove comments and preprocessor lines (with continuations); keep line structure."""
    out = []
    i = 0
    n = len(text)
    at_line_start = True
    while i < n:
        c = text[i]
        if at_line_start:
            j = i
            while j < n and text[j] in " \t":
                j += 1
            if j < n and text[j] == "#":
                # Preprocessor directive, possibly continued with backslashes.
                while j < n and text[j] != "\n":
                    if text[j] == "\\" and j + 1 < n and text[j + 1] == "\n":
                        j += 2
                        out.append("\n")
                        continue
                    if text.startswith("/*", j):
                        end = text.find("*/", j + 2)
                        out.append("\n" * text.count("\n", j, end))
                        j = end + 2
                        continue
                    j += 1
                i = j
                continue
            at_line_start = False
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            out.append("\n" * text.count("\n", i, j))
            i = j + 2
            continue
        if c == '"' or (c == "R" and text.startswith('R"', i)) or c == "'":
            match = TOKEN.match(text, i)
            if match and (match.group("raw") or match.group("string") or match.group("char")):
                out.append('""')
                i = match.end()
                continue
        if c == "\n":
            at_line_start = True
        out.append(c)
        i += 1
    return "".join(out)


def tokens(text):
    """The tokens of `text` and the line of each."""
    words, lines = [], []
    line, position = 1, 0
    for match in TOKEN.finditer(text):
        line += text.count("\n", position, match.start())
        position = match.start()
        words.append(match.group(0))
        lines.append(line)
    return words, lines


def skip_balanced(toks, i, open_, close):
    """toks[i] is `open_`; return the index after the matching `close`."""
    depth = 0
    while i < len(toks):
        if toks[i] == open_:
            depth += 1
        elif toks[i] == close:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return i


def skip_template_args(toks, i):
    """toks[i] is `<` of a template parameter or argument list; return the index after its `>`."""
    depth = 0
    while i < len(toks):
        t = toks[i]
        if t in "([{":
            i = skip_balanced(toks, i, t, {"(": ")", "[": "]", "{": "}"}[t])
            continue
        if t == "<":
            depth += 1
        elif t == ">":
            depth -= 1
            if depth == 0:
                return i + 1
        elif t == ">>":
            depth -= 2
            if depth <= 0:
                return i + 1
        i += 1
    return i


def declared_name(decl):
    """The name a namespace-scope declaration introduces, or None. `decl` is the token list up to `;` or `{`."""
    toks = list(decl)
    # Drop leading attributes and template headers.
    changed = True
    while changed and toks:
        changed = False
        if toks[0] == "template":
            if len(toks) > 1 and toks[1] == "<":
                if len(toks) > 2 and toks[2] == ">":
                    return None  # explicit specialization of an existing template
                toks = toks[skip_template_args(toks, 1):]
            else:
                return None  # explicit instantiation (`template class x<int>;`)
            changed = True
        elif toks[0] == "[" and len(toks) > 1 and toks[1] == "[":
            toks = toks[skip_balanced(toks, 0, "[", "]"):]
            changed = True
        elif toks[0] == "extern" and len(toks) > 1 and toks[1] == "template":
            return None
        elif toks[0] in ("export",):
            toks = toks[1:]
            changed = True
    if not toks:
        return None
    if toks[0] == "static_assert" or toks[0] == "using" and len(toks) > 1 and toks[1] == "namespace":
        return None
    if toks[0] == "namespace":  # namespace alias
        return toks[1] if len(toks) > 2 and toks[2] == "=" else None
    if toks[0] == "using":
        if len(toks) > 2 and toks[2] == "=":
            return toks[1]
        # using-declaration: the last component names the entity.
        names = [t for t in toks[1:] if re.fullmatch(r"[A-Za-z_]\w*", t) and t != "typename"]
        return names[-1] if names else None
    if toks[0] == "concept" or (toks[0] in ("class", "struct", "union", "enum")):
        k = 1
        if toks[0] == "enum" and k < len(toks) and toks[k] in ("class", "struct"):
            k += 1
        while k < len(toks) and toks[k] == "[":
            k = skip_balanced(toks, k, "[", "]")
        while k < len(toks) and toks[k] in ("alignas",):
            k = skip_balanced(toks, k + 1, "(", ")")
        if k >= len(toks) or not re.fullmatch(r"[A-Za-z_]\w*", toks[k]):
            return None
        name = toks[k]
        # `struct x<…>` is a partial or explicit specialization; `struct std::…` specializes elsewhere.
        if k + 1 < len(toks) and toks[k + 1] in ("<", "::"):
            return None
        # `struct x y;` or `class x* f();` declares something else of type x: fall through to the general case.
        rest = toks[k + 1:]
        if not rest or rest[0] in (":", "final", "{") or toks[0] == "concept" or toks[0] == "enum":
            return name
        toks = rest
    # Variables and functions: the declarator name is the identifier before `(`, `=`, `{`, `[` or the end,
    # outside any parentheses or template argument list.
    depth = 0
    last_ident = None
    qualified = False
    i = 0
    while i < len(toks):
        t = toks[i]
        if t == "<" and depth == 0 and last_ident is not None:
            i = skip_template_args(toks, i)
            continue
        if t == "operator":
            return None  # operators are found by ADL
        if t == "(":
            if depth == 0:
                if i > 0 and toks[i - 1] in ("alignas", "decltype", "noexcept", "requires", "__attribute__"):
                    i = skip_balanced(toks, i, "(", ")")
                    continue
                break
        if t == "[" and i + 1 < len(toks) and toks[i + 1] == "[":
            i = skip_balanced(toks, i, "[", "]")
            continue
        if t in ("=", "{", "[", ";") and depth == 0:
            break
        if t == "->":
            return None  # deduction guide: `name(args) -> name<…>` is caught before this, so a stray arrow
        if re.fullmatch(r"[A-Za-z_]\w*", t) and t not in KEYWORDS_SKIPPED:
            last_ident = t
            qualified = i > 0 and toks[i - 1] == "::"
        elif t == "::":
            pass
        i += 1
    if qualified:
        return None  # `type x::name(…)` defines a member (or redeclares a name) declared elsewhere
    return last_ident


def is_deduction_guide(decl, classes):
    return len(decl) > 1 and decl[1] == "(" and "->" in decl and decl[0] in classes


def scan(path):
    """Return (qualified name, line, forward) for every namespace-scope declaration in `path`. `forward` is true for
    a class declaration without a body (`struct x;`), which only names a type another header defines."""
    toks, lines = tokens(strip(path.read_text()))
    found = []
    namespaces = []  # stack of (namespace components or None for a non-namespace block)
    decl = []
    i = 0
    start = 0
    classes = set()

    def current():
        parts = []
        for entry in namespaces:
            parts.extend(entry)
        return parts

    while i < len(toks):
        t = toks[i]
        if t == "namespace" and not decl:
            j = i + 1
            parts = []
            while j < len(toks) and toks[j] not in ("{", "=", ";"):
                if toks[j] not in ("::", "inline"):
                    parts.append(toks[j])
                j += 1
            if j < len(toks) and toks[j] == "{":
                namespaces.append(parts)
                i = j + 1
                continue
            # namespace alias: read as an ordinary declaration
        if t == "extern" and not decl and i + 2 < len(toks) and toks[i + 1] == '""' and toks[i + 2] == "{":
            namespaces.append([])
            i += 3
            continue
        if t == "}" and not decl:
            if namespaces:
                namespaces.pop()
            i += 1
            continue
        if t == ";":
            if decl:
                record(found, current(), decl, classes, lines[start], forward=True)
            decl = []
            i += 1
            continue
        if t == "{":
            # A class, enum or function body, or a brace initializer: record the declaration, then skip the body.
            record(found, current(), decl, classes, lines[start] if decl else lines[i], forward=False)
            i = skip_balanced(toks, i, "{", "}")
            # A class or enum definition, or a variable initializer, still needs its `;`; a function body does not.
            if i < len(toks) and toks[i] == ";":
                i += 1
            elif i < len(toks) and toks[i] not in ("}",) and decl and decl[0] in ("class", "struct", "union", "enum"):
                # `struct x {…} value;` – rare; drop the declarator.
                while i < len(toks) and toks[i] != ";":
                    i += 1
                i += 1
            elif i < len(toks) and decl and is_initializer(decl):
                while i < len(toks) and toks[i] != ";":
                    i += 1
                i += 1
            decl = []
            continue
        if t == "(":
            end = skip_balanced(toks, i, "(", ")")
            if not decl:
                start = i
            decl.extend(toks[i:end])
            i = end
            continue
        if t == "<" and decl and re.fullmatch(r"[A-Za-z_]\w*|template|>", decl[-1] or ""):
            end = skip_template_args(toks, i)
            decl.extend(toks[i:end])
            i = end
            continue
        if not decl:
            start = i
        decl.append(t)
        i += 1
    return found


def is_initializer(decl):
    """True when `{` after `decl` starts a variable's brace initializer (it is followed by `;`)."""
    return decl and decl[-1] not in (")", "const", "noexcept", "override", "final") and "(" not in decl


def record(found, scope, decl, classes, line, forward):
    if not decl or not scope:
        return
    if scope[0] == "std":
        return
    if is_deduction_guide(decl, classes):
        return
    name = declared_name(decl)
    if not name:
        return
    if decl[0] in ("class", "struct", "union") or (decl[0] == "template" and any(t in ("class", "struct") for t in decl)):
        classes.add(name)
    forward = forward and len(decl) >= 2 and decl[-2] in ("class", "struct", "union")
    found.append(("::".join(scope + [name]), line, forward))


def internal(qualified):
    parts = qualified.split("::")
    return "detail" in parts[:-1] or parts[-1].endswith("_access")


INCLUDE_LINE = re.compile(r"^\s*#\s*include\s*<(pace/[^>]+)>", re.MULTILINE)


def include_closure(header, cache={}):
    """Every PACE header `header` (a path under include/) includes, directly or not, itself included. Conditional
    includes count: the check asks whether a module can see a declaration in some build."""
    if header in cache:
        return cache[header]
    seen = set()
    pending = [header]
    while pending:
        current = pending.pop()
        if current in seen or not (INCLUDE / current).is_file():
            continue
        seen.add(current)
        pending.extend(INCLUDE_LINE.findall((INCLUDE / current).read_text()))
    cache[header] = seen
    return seen


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--list", action="store_true", help="print every namespace-scope name found")
    arguments = parser.parse_args()

    modules = json.loads(SPEC.read_text())["modules"]
    exported = {entry["name"]: module for module, spec in modules.items() for entry in spec["exports"]}

    declarations = []  # (name, header relative to include/, line, forward)
    for header in sorted((INCLUDE / "pace").rglob("*.hpp")):
        relative = header.relative_to(INCLUDE).as_posix()
        for name, line, forward in scan(header):
            declarations.append((name, relative, line, forward))
    declared = {name for name, _, _, _ in declarations}
    if arguments.list:
        for name, header, line, forward in declarations:
            state = (f"pace.{exported[name]}" if name in exported else "internal" if internal(name)
                     else "NOT EXPORTED")
            print(f"include/{header}:{line}: {name}{' (forward)' if forward else ''}\t{state}")
        return 0

    errors = []
    reported = set()
    for name, header, line, forward in declarations:
        where = f"include/{header}:{line}"
        if internal(name):
            continue
        if name not in exported:
            if name not in reported:
                reported.add(name)
                errors.append(f"{where}: {name} is neither exported by modules/exports.json nor in a detail "
                              "namespace nor a *_access struct")
            continue
        module = exported[name]
        visible = set(include_closure(f"pace/{modules[module]['header']}"))
        for extra in modules[module].get("overloads_from", []):
            visible |= include_closure(f"pace/{extra['header']}")
        if forward or header in visible:
            continue
        # A using-declaration exports the overloads visible where it stands, so an overload declared in a header
        # the exporting module does not include is exported by no module. Fix: include the header from that
        # module's header, or list it in the module's "overloads_from" in exports.json.
        errors.append(f"{where}: this declaration of {name} is in a header that pace.{module} "
                      f"(<pace/{modules[module]['header']}>) does not include, so no module exports it")
    for name, module in sorted(exported.items()):
        if name not in declared:
            errors.append(f"modules/exports.json: pace.{module} exports {name}, which no header in include/pace "
                          "declares")
    for error in errors:
        print(error, file=sys.stderr)
    if errors:
        print(f"{len(errors)} problem(s). Export public API in modules/exports.json (then run "
              "scripts/generate_modules.py) or move implementation support into a detail namespace.", file=sys.stderr)
        return 1
    print(f"check_exports: {len(declared)} namespace-scope names in include/pace, "
          f"{sum(1 for name in declared if name in exported)} exported, the rest internal.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
