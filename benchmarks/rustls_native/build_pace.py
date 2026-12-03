"""Compile the isolated PACE peer with fixed ECH GREASE settings."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from instrument import instrument, replace_once, timed_identity_check

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aws_lc_include", type=Path)
    parser.add_argument("libcrypto", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--verification-timing", action="store_true")
    parser.add_argument("--source-root", type=Path, default=ROOT)
    parser.add_argument("--detail", type=Path, metavar="AWSLC_NINJA_BUILD",
                        help="time client finishing and the actual provider identity check")
    args = parser.parse_args()
    root = args.source_root.resolve()
    with tempfile.TemporaryDirectory() as temp:
        stage = Path(temp)
        for name in ("ech.cpp", "handshake.cpp"):
            shutil.copy(root / "src/tls" / name, stage / name)
        subprocess.run(["patch", "-p1", "-i", HERE / "grease.patch"], cwd=stage, check=True)
        sources = sorted((root / "src/crypto").glob("*.cpp"))
        flags = []
        objects = []
        if args.verification_timing or args.detail:
            hooks = {"certificates.cpp": [("bool detail::verify_handshake_signature(", "signature"),
                                          ("detail::parsed_certificate detail::parse_leaf(", "leaf"),
                                          ("void detail::provider_access::verify_server(", "chain")]}
            flags = ["-DPACE_BENCH_VERIFICATION_TIMING", "-I", HERE]
            if args.detail:
                flags.append("-DPACE_BENCH_DETAIL")
                objects.append(timed_identity_check(args.detail.resolve(), stage))
                hooks["key_exchange.cpp"] = [("buffer agree(", "agreement"), ("buffer decapsulate(", "kem")]
                handshake = stage / "handshake.cpp"
                transcript_hooks = [("buffer transcript_hash() const", "transcript"),
                                    ("void record(bytes message)", "transcript")]
                if "void start_transcript_hash()" in handshake.read_text():
                    transcript_hooks.append(("void start_transcript_hash()", "transcript"))
                content = instrument(handshake, transcript_hooks)
                original = "auto shared = shares.at(selected_group)->finish(remote);\n        shares.clear();"
                timed = ("buffer shared;\n        { verification_timing::timer kx{verification_timing::kx};\n"
                         "          shared = shares.at(selected_group)->finish(remote); shares.clear(); }")
                handshake.write_text(replace_once(content, original, timed))
            for name, functions in hooks.items():
                original = root / "src/crypto" / name
                sources.remove(original)
                content = instrument(original, functions)
                if args.detail and name == "certificates.cpp":
                    start = "auto* params = X509_STORE_CTX_get0_param(ctx.get());"
                    end = "check(X509_verify_cert(ctx.get()) == 1);"
                    content = replace_once(content, start, "{ verification_timing::timer name_setup{verification_timing::hostname};\n" + start)
                    content = replace_once(content, end, "}\n    " + end)
                (stage / name).write_text(content)
                sources.append(stage / name)
        unified = (root / "src/tls/config.cpp").is_file()
        if unified:
            sources.append(root / "src/tls/config.cpp")
        sources.extend(root / "src/tls" / (name + ".cpp") for name in
                       ("client_hello", "handshake12", "record", "session", "ticket"))
        syslibs = ["-framework", "Security", "-framework", "CoreFoundation"] if sys.platform == "darwin" else ["-ldl"]
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O3", "-g1", "-DNDEBUG",
                        "-DPACE_HAS_CRYPTO", "-DPACE_HAS_TLS" if unified else "-DPACE_HAS_NATIVE_TLS", "-I", root / "include", "-I", root / "src",
                        "-I", args.aws_lc_include, *flags, HERE / "pace.cpp", *sources, stage / "ech.cpp",
                        stage / "handshake.cpp", *objects, args.libcrypto, *syslibs, "-pthread", "-o", args.output], check=True)

if __name__ == "__main__":
    main()
