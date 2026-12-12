#!/usr/bin/env python3
"""Check benchmark correctness in CI; discard all timings and retain only pass/fail."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from types import SimpleNamespace

from compare_resource_profiles import PROFILES, run_probe
from run_benchmarks import check_memory_provider, validate_record as validate_echo
from run_components import OPERATIONS, validate_record as validate_component
from run_scaling import MODES, validate_record as validate_scaling


def executable(build_dir, name):
    matches = [path for filename in (name, name + ".exe")
               for path in build_dir.rglob(filename) if path.is_file()]
    if len(matches) != 1:
        raise ValueError(f"expected exactly one {name} executable under {build_dir}, found {len(matches)}")
    return matches[0].resolve()


def run_json(binary, arguments):
    result = subprocess.run([str(binary), *arguments], text=True, capture_output=True, timeout=30)
    if result.returncode:
        raise RuntimeError(f"{binary.name} failed ({result.returncode}): {result.stderr.strip()}")
    # Never print or persist the benchmark's stdout: it contains measurements.
    value = json.loads(result.stdout)
    if not isinstance(value, dict):
        raise ValueError(f"{binary.name} did not return a JSON object")
    return value


def resource_profiles(build_dir):
    checks = []
    probes = ["wakeups"]
    if sys.platform in ("linux", "darwin"):
        probes.extend(("udp", "udp_parked", "h2", "tls", "websocket", "dns_cpu", "http1"))
    for probe in probes:
        binary = executable(build_dir, f"pace_profile_{probe}")
        for profile in PROFILES:
            record = run_probe(binary, probe, profile)
            if probe in ("udp", "udp_parked") and profile != "throughput":
                count = record["packets" if probe == "udp" else "sockets"]
                if record["retained_capacity_bytes"] > count * record["payload_bytes"] * 2:
                    raise ValueError("owned small packets retained oversized buffers")
            if probe == "websocket" and profile in ("low-memory", "balanced"):
                if record["send_small_bytes"] > record["connections"] * 4096:
                    raise ValueError("WebSocket sends retained oversized buffers")
                if profile == "low-memory" and (record["send_bulk_bytes"] > record["connections"] * 2048
                                                or record["read_bulk_bytes"] > record["connections"] * 2048):
                    raise ValueError("low-memory WebSocket retained oversized buffers after a large message")
            checks.append(f"resource_profile:{probe}:{profile}")
    return checks


def smoke(build_dir, profile_only):
    passed = []
    binary = executable(build_dir, "pace_bench")
    capabilities = run_json(binary, ["--list"])
    if capabilities.get("pace_profiling") is not profile_only:
        raise ValueError("benchmark instrumentation differs from the requested smoke mode")
    backends = ("pace",) if profile_only else ("pace", "asio", "libuv")
    if any(name not in capabilities.get("backends", []) for name in backends):
        raise ValueError("benchmark executable is missing a required backend")
    if capabilities.get("extended_metrics_version") != 2:
        raise ValueError("benchmark executable does not expose current result schemas")
    config = SimpleNamespace(clients=2, requests=32, warmup=4, bytes=64)
    for backend in backends:
        record = run_json(binary, ["--backend", backend, "--clients", str(config.clients),
                                  "--requests", str(config.requests), "--warmup", str(config.warmup),
                                  "--bytes", str(config.bytes), "--timeout-ms", "5000", "--trial", "1"])
        validate_echo(record, backend, 1, config, instrumented=profile_only, require_extended=True,
                      expected_memory_source=capabilities["peak_process_memory_source"], expected_metrics_version=2)
        passed.append(f"tcp_payload_and_schema:{backend}")
    if profile_only:
        return passed
    memory = check_memory_provider(binary, capabilities)
    passed.append(f"memory_provider_contract:{memory['status']}")
    passed.extend(resource_profiles(build_dir))

    binary = executable(build_dir, "pace_components")
    capabilities = run_json(binary, ["--list"])
    if capabilities.get("profiling_enabled") is not False or set(capabilities.get("components", [])) != set(OPERATIONS):
        raise ValueError("component executable does not expose the expected uninstrumented operations")
    config = SimpleNamespace(iterations=1000, warmup=32, depth=4, batch=64)
    for component in OPERATIONS:
        record = run_json(binary, ["--component", component, "--iterations", str(config.iterations),
                                  "--warmup", str(config.warmup), "--depth", str(config.depth),
                                  "--batch", str(config.batch), "--trial", "1"])
        validate_component(record, component, 1, config)
        passed.append(f"component_checksum:{component}")

    binary = executable(build_dir, "pace_scaling")
    capabilities = run_json(binary, ["--list"])
    if capabilities.get("profiling_enabled") is not False or set(capabilities.get("modes", [])) != set(MODES):
        raise ValueError("scaling executable does not expose the expected uninstrumented execution modes")
    config = SimpleNamespace(clients=2, requests=16, warmup=2, bytes=64, timeout_ms=5000)
    for mode in MODES:
        for workers in (1, 2):
            record = run_json(binary, ["--mode", mode, "--workers", str(workers), "--clients", str(config.clients),
                                      "--requests", str(config.requests), "--warmup", str(config.warmup),
                                      "--bytes", str(config.bytes), "--timeout-ms", str(config.timeout_ms), "--trial", "1"])
            validate_scaling(record, mode, workers, 1, config)
            passed.append(f"worker_counts_and_checksum:{mode}:{workers}")
    return passed


def removed_backend_options():
    passed = []
    env = {**os.environ, "XMAKE_CONFIGDIR": str(Path("build/removed-backend-config").resolve())}
    for protocol in ("quic", "http2", "http3"):
        option = f"--{protocol}_backend"
        command = ["xmake", "f", "-P", ".", "-c", "-o", "build/removed-backends", "--tests=y",
                   "--examples=n", "--http3=y", f"{option}=native", "-y"]
        result = subprocess.run(command, env=env, text=True, capture_output=True, timeout=60)
        diagnostic = result.stdout + result.stderr
        if result.returncode == 0 or f"{option} was removed" not in diagnostic or f"--{protocol}=y" not in diagnostic:
            raise RuntimeError(f"xmake did not reject {option} with its replacement (exit {result.returncode}). "
                               f"Diagnostic:\n{diagnostic[-4000:].strip()}")
        if re.search(r"=>[^\n]*\b(?:install|download|clone)\b|to install package", diagnostic, re.IGNORECASE):
            raise RuntimeError(f"xmake tried to resolve packages before rejecting {option}:\n{diagnostic}")
        passed.append(f"removed_option:{protocol}")
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--profile-only", action="store_true")
    parser.add_argument("--check-removed-backends", action="store_true")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.check_removed_backends:
        if args.build_dir or args.profile_only:
            parser.error("Removed-backend checks cannot be combined with executable smoke checks")
    elif not args.build_dir:
        parser.error("--build-dir is required for executable smoke checks")
    report = {"schema_version": 1, "kind": "functional_smoke", "status": "running",
              "revision": os.environ.get("GITHUB_SHA"), "platform": sys.platform,
              "performance_data_retained": False, "checks_passed": []}
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        report["checks_passed"] = removed_backend_options() if args.check_removed_backends else smoke(args.build_dir, args.profile_only)
        report["status"] = "passed"
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        report["status"] = "failed"
        report["error"] = str(error)
        raise
    finally:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for check in report["checks_passed"]:
        print("PASS " + check)
    print("Functional checks passed; no performance measurements retained.")


if __name__ == "__main__":
    main()
