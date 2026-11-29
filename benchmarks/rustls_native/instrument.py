"""Add timers to temporary copies of the exact sources used by each benchmark."""
import json
from pathlib import Path
import shlex
import subprocess


def replace_once(source, needle, replacement):
    if source.count(needle) != 1:
        raise ValueError(f"expected exactly one benchmark hook: {needle}")
    return source.replace(needle, replacement)


def time_function(source, signature, counter):
    pos = source.index("{", source.index(signature)) + 1
    return source[:pos] + f"\n    verification_timing::timer timer{{verification_timing::{counter}}};" + source[pos:]


def instrument(source, functions):
    content = source.read_text()
    for signature, counter in functions:
        content = time_function(content, signature, counter)
    return '#include "verification_timing.hpp"\n' + content


def timed_identity_check(build, stage):
    # Recompile just this object using the provider's own compiler and flags.
    # Keep check_id within X509_verify_cert at its normal position in validation.
    cache = (build / "CMakeCache.txt").read_text().splitlines()
    ninja = next(s.split("=", 1)[1] for s in cache if s.startswith("CMAKE_MAKE_PROGRAM:"))
    commands = json.loads(subprocess.check_output([ninja, "-C", build, "-t", "compdb"], text=True))
    entry, = [c for c in commands if c["file"].endswith("/x509/x509_vfy.c")]
    original = Path(entry["file"])
    source = replace_once(original.read_text(), "  ok = check_id(ctx);",
                          "  extern void pace_identity_begin(void);\n"
                          "  extern void pace_identity_end(void);\n"
                          "  pace_identity_begin();\n  ok = check_id(ctx);\n  pace_identity_end();")
    source = replace_once(source, "static int internal_verify(X509_STORE_CTX *ctx) {",
                          "extern int pace_issuer_verify(X509 *, EVP_PKEY *);\n"
                          "static int internal_verify(X509_STORE_CTX *ctx) {")
    source = replace_once(source, "X509_verify(xs, pkey)", "pace_issuer_verify(xs, pkey)")
    staged = stage / original.name
    staged.write_text(source)
    # Redirect the compiler output and dependency files to the temporary directory.
    args = shlex.split(entry["command"])
    obj = stage / "identity.o"
    args[args.index("-o") + 1] = str(obj)
    if "-MF" in args:
        args[args.index("-MF") + 1] = str(stage / "identity.d")
    args[args.index(str(original))] = str(staged)
    subprocess.run([*args, "-iquote", original.parent], cwd=entry["directory"], check=True)
    return obj
