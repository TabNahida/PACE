"""Regression checks for accepting benchmark evidence, using synthetic records."""

import importlib.util
import copy
import contextlib
import http.server
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest import mock


RUNNER_PATH = Path(__file__).resolve().parents[1] / "scripts" / "run_benchmarks.py"
SPEC = importlib.util.spec_from_file_location("pace_benchmark_runner", RUNNER_PATH)
RUNNER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RUNNER)
PROFILE_SPEC = importlib.util.spec_from_file_location("pace_profile_runner", RUNNER_PATH.with_name("run_profile.py"))
PROFILE = importlib.util.module_from_spec(PROFILE_SPEC)
with mock.patch.dict(sys.modules, {"run_benchmarks": RUNNER}):
    PROFILE_SPEC.loader.exec_module(PROFILE)
GATEWAY_SPEC = importlib.util.spec_from_file_location("pace_gateway_runner", RUNNER_PATH.with_name("run_gateway_benchmarks.py"))
GATEWAY = importlib.util.module_from_spec(GATEWAY_SPEC)
BASELINE_SPEC = importlib.util.spec_from_file_location("pace_baseline_runner", RUNNER_PATH.with_name("run_baseline.py"))
BASELINE = importlib.util.module_from_spec(BASELINE_SPEC)
with mock.patch.object(sys, "path", [str(RUNNER_PATH.parent), *sys.path]):
    GATEWAY_SPEC.loader.exec_module(GATEWAY)
    BASELINE_SPEC.loader.exec_module(BASELINE)


class GatewaySourceRevisionTests(unittest.TestCase):
    def test_root_build_file_is_included_alongside_module_rules(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            (root / "xmake").mkdir()
            (root / "xmake/options.lua").write_text("options")
            (root / "xmake.lua").write_text("project")
            self.assertEqual(GATEWAY.source_hashes(root), {
                name: GATEWAY.digest(root / name) for name in ("xmake.lua", "xmake/options.lua")})

    def test_records_the_commit_at_the_requested_root(self):
        root = Path("/checkout").resolve()
        with mock.patch.object(GATEWAY.subprocess, "check_output", side_effect=[str(root) + "\n", "abcd\n"]) as git:
            self.assertEqual(GATEWAY.source_revision(root), "abcd")
        self.assertEqual([call.kwargs["cwd"] for call in git.call_args_list], [root, root])

    def test_does_not_attribute_a_nested_source_export_to_its_enclosing_checkout(self):
        root = Path("/checkout").resolve()
        with mock.patch.object(GATEWAY.subprocess, "check_output", return_value=str(root)) as git:
            self.assertIsNone(GATEWAY.source_revision(root / "export"))
            self.assertEqual(git.call_count, 1)

    def test_manifest_and_summary_agree_for_a_nested_source_export(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory).resolve()
            source, output = root / "export", root / "output"
            source.mkdir()
            args = SimpleNamespace(source=source, build_dir=source, output=output,
                                   repeats=1, label="test", quick=True)
            with mock.patch.object(BASELINE.subprocess, "check_output", return_value=str(root)) as git, \
                 mock.patch.object(BASELINE, "host", return_value={}), \
                 mock.patch.object(BASELINE.platform, "platform", return_value="test platform"):
                self.assertEqual(BASELINE.Baseline(args).measure([]), 0)
            manifest = json.loads((output / "manifest.json").read_text())
            self.assertEqual(manifest["source"], dict(revision=None, describe=None, status=None))
            self.assertEqual((output / "README.md").read_text().splitlines()[0],
                             "# Baseline: source revision unavailable")
            self.assertEqual([call.args[0] for call in git.call_args_list if call.kwargs["cwd"] == source],
                             [["git", "rev-parse", "--show-toplevel"]])

    def test_accepts_a_tree_without_git_metadata_or_git_itself(self):
        for failure in (FileNotFoundError(), subprocess.CalledProcessError(128, "git")):
            with self.subTest(failure=failure), mock.patch.object(GATEWAY.subprocess, "check_output", side_effect=failure):
                self.assertIsNone(GATEWAY.source_revision(Path("/export")))

    def test_hashes_are_relative_to_the_same_source_tree(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "src").mkdir()
            source = root / "src" / "sample.cpp"
            source.write_text("int main() {}\n")
            self.assertEqual(GATEWAY.source_hashes(root), {"src/sample.cpp": GATEWAY.digest(source)})


class GatewayWorkerBackendTests(unittest.TestCase):
    def test_requires_a_report_from_every_worker(self):
        self.assertEqual(GATEWAY.validate_worker_backends("workers io_uring io_uring\n", "io_uring", 2),
                         ["io_uring", "io_uring"])
        for line in ("workers io_uring epoll", "workers epoll io_uring", "workers io_uring", "io_uring", "",
                     "workers io_uring io_uring io_uring"):
            with self.subTest(line=line), self.assertRaisesRegex(ValueError, "2 serving workers"):
                GATEWAY.validate_worker_backends(line, "io_uring", 2)

    def test_accepts_the_single_backend_line_of_an_older_baseline_gateway(self):
        self.assertEqual(GATEWAY.validate_worker_backends("epoll\n", "epoll", 4, legacy=True), ["epoll"])
        self.assertEqual(GATEWAY.validate_worker_backends("workers epoll epoll\n", "epoll", 2, legacy=True),
                         ["epoll", "epoll"])
        for line in ("io_uring", "", "epoll epoll"):
            with self.subTest(line=line), self.assertRaisesRegex(ValueError, "4 serving workers"):
                GATEWAY.validate_worker_backends(line, "epoll", 4, legacy=True)


class GatewayTransportEnvironmentTests(unittest.TestCase):
    def test_trial_overrides_and_records_transport_settings_per_binary(self):
        args = SimpleNamespace(pace="candidate", baseline="reference", baseline_backend="io_uring",
                               origin="origin", nginx="nginx", load="load", bytes=4,
                               connections=1, iterations=1, warmup=0, timeout=2)
        pinned = {"PACE_IO_BACKEND": "epoll", "PACE_URING_MODE": "completion", "PACE_URING_ACCEPT": "multishot",
                  "PACE_TCP_ZEROCOPY": "off", "PACE_QUIC_UDP": "offload", "PACE_IOCP_MODE": "completion"}
        inherited = dict.fromkeys(pinned, "uncontrolled")
        inherited["PATH"] = "/bin"
        record = {"validated": True, "completed_requests": 1}
        for backend, binary, settings in (("epoll", "candidate", pinned),
                                           ("baseline", "reference", {**pinned, "PACE_IO_BACKEND": "io_uring"}),
                                           ("nginx", "nginx", {})):
            with self.subTest(backend=backend), \
                 mock.patch.dict(GATEWAY.os.environ, inherited, clear=True), \
                 mock.patch.object(GATEWAY.subprocess, "Popen") as popen, \
                 mock.patch.object(GATEWAY, "wait_listening"), \
                 mock.patch.object(GATEWAY, "wait_worker_backends"), \
                 mock.patch.object(GATEWAY, "measure_load", return_value=(dict(record), {}, {}, {}, {})):
                popen.return_value.poll.return_value = 0
                row = GATEWAY.run_trial(args, backend, "proxy", 1)
                self.assertEqual(row["transport_environment"], {"frontend": settings, "origin": pinned, "load": {}})
                self.assertEqual([call.args[0][0] for call in popen.call_args_list],
                                 ["origin", "origin", binary, "load"])
                self.assertEqual([call.kwargs["env"] for call in popen.call_args_list],
                                 [{"PATH": "/bin", **env} for env in (pinned, pinned, settings, {})])


class GatewaySiteTests(unittest.TestCase):
    @unittest.skipUnless(os.name == "posix", "the Linux launcher uses a POSIX shell")
    def test_launcher_keeps_quick_and_extended_runs_opt_in(self):
        script = RUNNER_PATH.parents[1] / "benchmarks/run_gateway_matrix.sh"
        # Capture the launcher's arguments without starting servers or load generators.
        trace = r'python3() { printf "%s\n" "$@" END; }; file=$1; shift; . "$file"'

        def jobs(*scope):
            with tempfile.TemporaryDirectory() as work:
                result = subprocess.check_output(
                    ["sh", "-c", trace, "sh", script, "bin", "results", *scope], cwd=work, text=True)
            output = []
            for chunk in result.split("END\n")[:-1]:
                tokens = chunk.splitlines()
                self.assertIn("bin/pace_http_gateway", tokens)
                self.assertIn("bin/pace_http_load", tokens)
                args = {k: v for k, v in zip(tokens, tokens[1:]) if k.startswith("--")}
                output.append((Path(args["--output"]).stem, args["--backends"], args.get("--workers", "1,4"),
                               args["--connections"], args["--bytes"], args["--seconds"], args["--repeats"]))
            return output

        app = "app-epoll,app-io_uring,nginx,pingora"
        self.assertEqual(jobs("--quick"), [("quick", app, "4", "32", "4096", "5", "3")])
        self.assertEqual(jobs(), jobs("--focused"))
        for flag in ("--focused", "--full"):
            sizes = (4096, 65536) if flag == "--focused" else (4096, 64, 65536)
            expected = [(f"headroom4-{size}", "app-epoll,app-io_uring,nginx", "4", "256", str(size), "3", "1")
                        for size in sizes]
            if flag == "--focused":
                expected += [("site-4096-32", app, "1,4", "32", "4096", "30", "5"),
                             ("site-4096-256", app, "4", "256", "4096", "30", "5"),
                             ("site-65536-32", app, "4", "32", "65536", "30", "5")]
            else:
                for size in sizes:
                    for count in ("32", "256"):
                        for scenario, peers in (("proxy_site", app), ("proxy_fixed", "epoll,io_uring,nginx,pingora")):
                            expected.append((f"{scenario}-{size}-{count}", peers, "1,4", count, str(size), "30", "5"))
                expected.append(("buffering", "nginx,nginx-stream", "1,4", "32", "65536", "30", "5"))
                expected.extend((f"rate-{w}", app, w, "32", "4096", "30", "5") for w in ("1", "4"))
            self.assertEqual(jobs(flag), expected)

    def test_nginx_config_limits_the_host_and_disables_response_caching(self):
        nginx = GATEWAY.nginx_config(Path("/tmp/site"), 8000, 4, "proxy_site", [9001, 9002])
        self.assertIn("worker_processes 4;", nginx)
        self.assertIn("default_server reuseport; return 404;", nginx)
        self.assertIn("server_name localhost; location /", nginx)
        self.assertNotIn("proxy_cache", nginx)
        for port in (9001, 9002):
            self.assertIn(f"127.0.0.1:{port}", nginx)

    def test_rejects_incomplete_or_duplicate_forwarding(self):
        GATEWAY.check_origins([5, 6], 11)
        for counts in ([0, 11], [11], [5, 5], [6, 6]):
            with self.subTest(counts=counts), self.assertRaises(ValueError):
                GATEWAY.check_origins(counts, 11)

    def test_timed_run_counts_warmup_and_requires_a_full_interval(self):
        args = SimpleNamespace(pace="origin", pingora="peer", load="load", bytes=4, seconds=30,
                               connections=2, iterations=1, warmup=3, timeout=45)
        record = {"validated": True, "completed_requests": 20, "elapsed_seconds": 30}
        with mock.patch.object(GATEWAY.subprocess, "Popen") as popen, \
             mock.patch.object(GATEWAY, "wait_listening"), \
             mock.patch.object(GATEWAY, "wait_worker_backends"), \
             mock.patch.object(GATEWAY, "probe", side_effect=[b"", b"13", b"13", b""]) as probe, \
             mock.patch.object(GATEWAY, "measure_load", return_value=(record, {}, {}, {}, {})):
            popen.return_value.poll.return_value = 0
            row = GATEWAY.run_trial(args, "pingora", "proxy_site", 4)
            self.assertEqual(row["origin_requests_including_warmup"], [13, 13])
            self.assertEqual(probe.call_args_list[0].args[1:], ("unmatched.invalid", "/data.bin", 404))
            self.assertEqual(popen.call_args_list[0].args[0][1], "counted-origin")
            self.assertEqual(popen.call_args_list[2].args[0][2], "4")
            self.assertEqual(popen.call_args_list[3].args[0][-2:], ["--measurement-barriers", "30"])
            record["elapsed_seconds"] = 29
            with self.assertRaisesRegex(ValueError, "incomplete"):
                GATEWAY.run_trial(args, "pingora", "proxy_site", 4)


class GatewayLoadTests(unittest.TestCase):
    def test_request_weighted_percentiles_and_cpu(self):
        def sample(n, us):
            return dict(validated=True, completed_requests=n, header_bytes=115 * n, payload_bytes=64,
                        latency_us=[[us, n]], connections=2, client_cpu_seconds=.3)

        result = GATEWAY.combine_loads([sample(990, 70), sample(10, 500)], 2)
        self.assertEqual(result["p99_us"], 70)
        self.assertEqual(result["connections"], 4)
        self.assertEqual(result["client_cpu_seconds"], .6)
        self.assertEqual(result["response_header_bytes"], 115)
        self.assertEqual(result["requests_per_second"], 500)
        self.assertNotIn("latency_us", result["clients"][0])
        with self.assertRaises(ValueError):
            GATEWAY.combine_loads([{**sample(5, 70), "completed_requests": 6}], 2)
        with self.assertRaises(ValueError):
            GATEWAY.combine_loads([sample(1, 10), {**sample(1, 20), "payload_bytes": 128}], 2)

    def test_reuse_counts_new_connections_per_origin(self):
        self.assertAlmostEqual(GATEWAY.upstream_reuse([40, 60], [3, 7]), .9)
        for uses in ([0, 2], [41, 1], [2], [2, 1, 1]):
            with self.assertRaises(ValueError):
                GATEWAY.upstream_reuse([40, 60], uses)

    def test_fixed_route_does_not_require_a_virtual_host(self):
        text = GATEWAY.nginx_config(Path("/tmp/site"), 8000, 1, "proxy_fixed", [9001, 9002])
        self.assertNotIn("server_name", text)
        self.assertNotIn("return 404", text)
        self.assertIn("proxy_pass http://origin", text)
        self.assertNotIn("proxy_cache", text)


class GatewayCpuAffinityTests(unittest.TestCase):
    def test_each_child_inherits_its_own_recorded_mask(self):
        args = SimpleNamespace(pace="candidate", origin="origin", load="load", bytes=4,
                               connections=1, iterations=1, warmup=0, timeout=2,
                               frontend_cpus=[2, 3, 4, 5], origin_cpus=[[6, 7], [8, 9]], load_cpus=[10])
        record = {"validated": True, "completed_requests": 1}
        with mock.patch.object(GATEWAY.os, "sched_getaffinity", create=True, return_value=set(range(16))), \
             mock.patch.object(GATEWAY.subprocess, "Popen") as popen, \
             mock.patch.object(GATEWAY, "wait_listening"), \
             mock.patch.object(GATEWAY, "wait_worker_backends"), \
             mock.patch.object(GATEWAY, "measure_load", return_value=(record, {}, {}, {}, {})):
            popen.return_value.poll.return_value = 0
            row = GATEWAY.run_trial(args, "epoll", "proxy", 1)
            self.assertEqual(row["cpu_affinity"], {"frontend": [2], "origins": [[6, 7], [8, 9]], "load": [10]})
            self.assertEqual([call.args[0][:4] for call in popen.call_args_list],
                             [["taskset", "-c", "6,7", "origin"], ["taskset", "-c", "8,9", "origin"],
                              ["taskset", "-c", "2", "candidate"], ["taskset", "-c", "10", "load"]])

    def test_rejects_overlapping_or_unavailable_cpus(self):
        args = SimpleNamespace(frontend_cpus=[2, 3], origin_cpus=[[4, 5], [6, 7]], load_cpus=[7])
        with mock.patch.object(GATEWAY.os, "sched_getaffinity", create=True, return_value=set(range(8))):
            with self.assertRaisesRegex(ValueError, "disjoint"):
                GATEWAY.cpu_affinity(args, 2, True)
            args.load_cpus = [8]
            with self.assertRaisesRegex(ValueError, "within the runner"):
                GATEWAY.cpu_affinity(args, 2, True)


@unittest.skipIf(sys.platform == "win32", "gateway load uses POSIX pipe readiness")
class GatewayMeasurementBarrierTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "linux" and shutil.which("c++"), "requires the Linux epoll load client")
    def test_fixed_rate_waits_for_the_last_slot_before_signaling_completion(self):
        class Origin(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", "1")
                self.end_headers()
                self.wfile.write(b"x")

            def log_message(self, *args):
                pass

        with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin) as origin:
            client = Path(tmp) / "load"
            source = RUNNER_PATH.parents[1] / "benchmarks/http_load.cpp"
            subprocess.run(["c++", "-std=c++20", "-pthread", source, "-o", client], check=True, timeout=60)
            thread = threading.Thread(target=origin.serve_forever, args=(.02,), daemon=True)
            thread.start()
            try:
                command = [client, str(origin.server_port), "1", "1", "1", "1", "--measurement-barriers", "1", "1"]
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, text=True) as load:
                    try:
                        GATEWAY.wait_load_barrier(load, "READY", 5)
                        start = time.monotonic()
                        load.stdin.write("G")
                        load.stdin.flush()
                        GATEWAY.wait_load_barrier(load, "MEASURED", 5)
                        wall = time.monotonic() - start
                        stdout, error = load.communicate("F", timeout=5)
                    finally:
                        if load.poll() is None:
                            load.kill()
                    self.assertEqual(load.returncode, 0, error)
                    data = json.loads(stdout)
                    self.assertEqual(data["completed_requests"], 1)
                    self.assertGreaterEqual(wall, 1)
                    self.assertLessEqual(data["elapsed_seconds"], wall + .001)
            finally:
                origin.shutdown()
                thread.join()

    def test_frontend_is_sampled_before_the_load_generator_can_tear_down(self):
        client = """
import sys
from pathlib import Path

print("READY", flush=True)
assert sys.stdin.read(1) == "G"
Path("measured").touch()
print("MEASURED", flush=True)
assert sys.stdin.read(1) == "F"
Path("teardown").touch()
print('{"validated": true}')
"""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)

            def snapshot():
                return (root / "measured").exists(), (root / "teardown").exists()

            with mock.patch.object(GATEWAY, "resources", side_effect=lambda _pid: snapshot()), \
                 mock.patch.object(GATEWAY, "host_snapshot", side_effect=snapshot), \
                 subprocess.Popen([sys.executable, "-c", client], cwd=root, text=True,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as load:
                try:
                    record, before, after, host_before, host_after = GATEWAY.measure_load(load, 42, 5, None)
                finally:
                    if load.poll() is None:
                        load.kill()
            self.assertEqual(record, {"validated": True})
            self.assertEqual((before, host_before), ((False, False), (False, False)))
            self.assertEqual((after, host_after), ((True, False), (True, False)))
            self.assertEqual(snapshot(), (True, True))


class GatewayResourcesTests(unittest.TestCase):
    @staticmethod
    def process(start, cpu, reaped=0, memory=1024):
        return {"start_ticks": start, "cpu_ticks": cpu, "reaped_cpu_ticks": reaped, "high_water_rss_bytes": memory}

    def test_stable_processes_produce_timed_cpu_and_peak_memory(self):
        before = {10: self.process(4, 2), 11: self.process(5, 3)}
        after = {10: self.process(4, 3), 11: self.process(5, 7)}
        row = GATEWAY.resource_delta(before, after, 10, 2)
        self.assertTrue(row["resource_measurement"]["valid"])
        self.assertEqual(row["server_cpu_seconds"], 5 / row["resource_measurement"]["clock_ticks_per_second"])
        self.assertEqual(row["server_process_high_water_rss_bytes"], 2048)

    def test_invalidates_replacement_disappearance_reset_and_incomplete_snapshot(self):
        before = {10: self.process(4, 2), 11: self.process(5, 3)}
        for after in ({11: self.process(5, 7)}, {10: self.process(4, 3)},
                      {10: self.process(4, 3), 12: self.process(6, 7)},
                      {10: self.process(4, 3), 11: self.process(6, 7)},
                      {10: self.process(4, 3, reaped=1), 11: self.process(5, 7)},
                      {10: self.process(4, 1), 11: self.process(5, 7)},
                      {10: self.process(4, 3), 11: self.process(5, 7, memory=None)}):
            with self.subTest(after=after):
                row = GATEWAY.resource_delta(before, after, 10, 2)
                self.assertFalse(row["resource_measurement"]["valid"])
                self.assertIsNone(row["server_cpu_seconds"])
                self.assertIsNone(row["server_process_high_water_rss_bytes"])
                self.assertIsNone(GATEWAY.summarize_metric([row], "server_cpu_seconds"))

    def test_reads_start_and_reaped_ticks_for_the_frontend_session(self):
        with tempfile.TemporaryDirectory() as directory:
            proc = Path(directory)
            for pid, session, seen in ((10, 10, True), (11, 10, False), (12, 12, True)):
                entry = proc / str(pid)
                entry.mkdir()
                fields = ["0"] * 20
                fields[0], fields[3], fields[11:15], fields[19] = "S", str(session), ["2", "3", "4", "5"], "6"
                (entry / "stat").write_text(f"{pid} (a ) tricky name) " + " ".join(fields) + "\n")
                if seen:
                    (entry / "status").write_text("VmHWM: 1 kB\n")
            self.assertEqual(GATEWAY.resources(10, proc),
                             {10: self.process(6, 5, 9), 11: self.process(6, 5, 9, None)})


class QuicBenchmarkEnvironmentTests(unittest.TestCase):
    def test_raw_records_and_manifest_capture_the_explicit_quic_probe_settings(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            runner = BASELINE.Baseline(SimpleNamespace(source=root, build_dir=root, output=root / "output",
                                                       repeats=1, label="test", quick=True))
            binary = root / f"pace_quic_transport{BASELINE.EXE}"
            binary.touch()
            with mock.patch.object(BASELINE, "LINUX", True), \
                 mock.patch.object(BASELINE.os, "environ", {"PACE_QUIC_UDP": "single", "PACE_IO_BACKEND": "io_uring",
                                                           "PACE_URING_MODE": "multishot"}), \
                 mock.patch.object(BASELINE.subprocess, "run", return_value=SimpleNamespace(
                     returncode=0, stdout="42,1024\n")) as run:
                runner.raw.mkdir(parents=True)
                suite = runner.quic_transport()
            expected = {"PACE_QUIC_UDP": "offload", "PACE_IO_BACKEND": "epoll", "PACE_URING_MODE": "completion"}
            self.assertEqual(suite["environment"], expected)
            records = [json.loads(line) for line in (runner.output / suite["raw"]).read_text().splitlines()]
            self.assertEqual(len(records), 2)
            self.assertEqual([record["environment"] for record in records], [expected, expected])
            self.assertEqual([call.kwargs["env"] for call in run.call_args_list], [expected, expected])


class BenchmarkRecordValidationTests(unittest.TestCase):
    def setUp(self):
        self.config = SimpleNamespace(clients=4, requests=2000, warmup=200, bytes=64)
        # These values exercise validation arithmetic; they are not measured results.
        self.record = {
            "benchmark": "tcp_echo", "backend": "pace", "trial": 1,
            "server_threads": 1, "client_threads": 4, "connections": 4,
            "pipeline": 1, "payload_bytes": 64, "requests_per_client": 2000,
            "warmup_per_client": 200, "completed_requests": 8000,
            "seconds": 1.0, "requests_per_second": 8000.0,
            "roundtrip_mib_per_second": 0.9765625,
            "p50_us": 10.0, "p99_us": 20.0, "max_us": 30.0,
            "payload_verified": True,
        }

    def validate(self, record):
        RUNNER.validate_record(record, "pace", 1, self.config)

    def test_accepts_complete_records_for_each_backend(self):
        for backend in ("pace", "asio", "libuv"):
            with self.subTest(backend=backend):
                record = {**self.record, "backend": backend, "trial": 3}
                RUNNER.validate_record(json.loads(json.dumps(record)), backend, 3, self.config)

    def test_accepts_printed_timing_precision(self):
        elapsed = 0.1234567894
        throughput = self.record["completed_requests"] / elapsed
        self.validate({**self.record, "seconds": round(elapsed, 9),
                       "requests_per_second": round(throughput, 9),
                       "roundtrip_mib_per_second": round(throughput * 128 / 1048576, 9)})

    def test_rejects_non_object_json(self):
        for value in (None, [], "result", 1, True):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.validate(value)

    def test_rejects_wrong_trial_backend_and_workload(self):
        incorrect = {
            "benchmark": "other", "backend": "asio", "trial": 2,
            "server_threads": 2, "client_threads": 8, "connections": 8,
            "pipeline": 2, "payload_bytes": 128, "requests_per_client": 1999,
            "warmup_per_client": 0, "completed_requests": 7999,
        }
        for field, value in incorrect.items():
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.validate({**self.record, field: value})

    def test_requires_true_boolean_payload_verification(self):
        for value in (False, 1, "true", None):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.validate({**self.record, "payload_verified": value})
        record = self.record.copy()
        del record["payload_verified"]
        with self.assertRaises(ValueError):
            self.validate(record)

    def test_rejects_wrong_types_for_workload_counts(self):
        for field, value in (("trial", True), ("completed_requests", 8000.0),
                             ("connections", "4")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.validate({**self.record, field: value})

    def test_rejects_missing_nonfinite_nonpositive_and_nonnumeric_metrics(self):
        metrics = ("seconds", "requests_per_second", "roundtrip_mib_per_second",
                   "p50_us", "p99_us", "max_us")
        for metric in metrics:
            for value in (float("nan"), float("inf"), -float("inf"), 0, -1, True, "10", None):
                with self.subTest(metric=metric, value=value), self.assertRaises(ValueError):
                    self.validate({**self.record, metric: value})
            record = self.record.copy()
            del record[metric]
            with self.subTest(metric=metric, value="missing"), self.assertRaises(ValueError):
                self.validate(record)

    def test_rejects_reversed_percentiles(self):
        for change in ({"p50_us": 21.0}, {"p99_us": 31.0}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.validate({**self.record, **change})

    def test_rejects_inconsistent_throughput_and_bandwidth(self):
        for change in ({"requests_per_second": 16000.0}, {"seconds": 2.0},
                       {"roundtrip_mib_per_second": 1.953125}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.validate({**self.record, **change})

    def diagnostic_record(self):
        return {**self.record, "instrumented": True, "pace_profile": {
            "window": RUNNER.PROFILE_WINDOW,
            "stages": [
                {"name": "reactor_run", "calls": 1, "inclusive_ns": 1000, "exclusive_ns": 100},
                {"name": "recv", "calls": 20, "inclusive_ns": 900, "exclusive_ns": 900},
            ],
        }}

    def test_accepts_explicit_instrumented_diagnostic_record(self):
        RUNNER.validate_record(self.diagnostic_record(), "pace", 1, self.config, instrumented=True)

    def test_rejects_profile_data_in_normal_comparison(self):
        with self.assertRaises(ValueError):
            self.validate(self.diagnostic_record())
        with self.assertRaises(ValueError):
            self.validate({**self.record, "pace_profile": self.diagnostic_record()["pace_profile"]})

    def test_requires_instrumented_flag_and_counters_together(self):
        for record in (self.record, {**self.record, "instrumented": True}):
            with self.subTest(record=record), self.assertRaises(ValueError):
                RUNNER.validate_record(record, "pace", 1, self.config, instrumented=True)
        for flag in (1, "true", None):
            with self.subTest(flag=flag), self.assertRaises(ValueError):
                RUNNER.validate_record({**self.diagnostic_record(), "instrumented": flag},
                                       "pace", 1, self.config, instrumented=True)

    def test_rejects_invalid_profile_window_and_stage_counters(self):
        invalid_profiles = [None, {}, {"window": "measured workload only", "stages": []}]
        profile = self.diagnostic_record()["pace_profile"]
        invalid_profiles += [{**profile, "stages": []}, {**profile, "stages": profile["stages"] * 2}]
        for change in ({"calls": -1}, {"calls": True}, {"inclusive_ns": 0.5},
                       {"exclusive_ns": 1001}, {"calls": 0}, {"name": ""},
                       {"calls": 0, "inclusive_ns": 0, "exclusive_ns": 0}, {"calls": 2}):
            altered = copy.deepcopy(profile)
            altered["stages"][0].update(change)
            invalid_profiles.append(altered)
        for invalid in invalid_profiles:
            with self.subTest(profile=invalid), self.assertRaises(ValueError):
                RUNNER.validate_record({**self.diagnostic_record(), "pace_profile": invalid},
                                       "pace", 1, self.config, instrumented=True)


class ExtendedMetricTests(unittest.TestCase):
    def setUp(self):
        fixture = BenchmarkRecordValidationTests()
        fixture.setUp()
        self.config, self.legacy = fixture.config, fixture.record
        self.record = {**self.legacy, "extended_metrics_version": 1, "p95_us": 15.0,
                       "latency_samples": 8000, "peak_process_memory": {
                           "bytes": 8 * 1048576, "source": "getrusage(RUSAGE_SELF).ru_maxrss_KiB",
                           "scope": RUNNER.MEMORY_SCOPE, "window": RUNNER.LEGACY_MEMORY_WINDOW}}

    def validate(self, record, **kwargs):
        RUNNER.validate_record(record, "pace", 1, self.config, **kwargs)

    def test_accepts_legacy_and_each_portable_memory_source(self):
        self.validate(self.legacy)
        for source in RUNNER.LEGACY_MEMORY_SOURCES:
            record = copy.deepcopy(self.record)
            record["peak_process_memory"]["source"] = source
            with self.subTest(source=source):
                self.validate(record, require_extended=True, expected_memory_source=source)

    def test_advertised_extension_cannot_silently_omit_all_new_fields(self):
        with self.assertRaises(ValueError):
            self.validate(self.legacy, require_extended=True)

    def test_rejects_partial_extension_and_wrong_versions(self):
        for field in RUNNER.EXTENDED_FIELDS:
            record = copy.deepcopy(self.record)
            del record[field]
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.validate(record)
        for version in (True, 0, 3, "1", None):
            with self.subTest(version=version), self.assertRaises(ValueError):
                self.validate({**self.record, "extended_metrics_version": version})

    def test_rejects_invalid_p95_and_sample_counts(self):
        for value in (True, None, "15", float("nan"), float("inf"), 0, 9.9, 20.1):
            with self.subTest(p95=value), self.assertRaises(ValueError):
                self.validate({**self.record, "p95_us": value})
        for value in (True, 8000.0, 7999, 8001, None):
            with self.subTest(samples=value), self.assertRaises(ValueError):
                self.validate({**self.record, "latency_samples": value})

    def test_rejects_invalid_peak_bytes_and_unidentified_measurement(self):
        for value in (True, None, "8", 1.5, 0, -1, 2**64, 1025):
            record = copy.deepcopy(self.record)
            record["peak_process_memory"]["bytes"] = value
            with self.subTest(bytes=value), self.assertRaises(ValueError):
                self.validate(record)
        for field in ("bytes", "source", "scope", "window"):
            record = copy.deepcopy(self.record)
            del record["peak_process_memory"][field]
            with self.subTest(missing=field), self.assertRaises(ValueError):
                self.validate(record)
        for field, value in (("source", "RSS"), ("source", []), ("scope", "server only"), ("window", "steady state")):
            record = copy.deepcopy(self.record)
            record["peak_process_memory"][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                self.validate(record)
        with self.assertRaises(ValueError):
            self.validate(self.record, expected_memory_source="GetProcessMemoryInfo.PeakWorkingSetSize")

    def test_summary_preserves_spread_for_all_latency_and_memory_metrics(self):
        second = copy.deepcopy(self.record)
        second.update(trial=2, p50_us=12, p95_us=17, p99_us=22, max_us=100)
        second["peak_process_memory"]["bytes"] = 12 * 1048576
        summary = RUNNER.summarize([self.record, second], ["pace"], 2)[0]
        for metric, median, low, high in (("p50_us", 11, 10, 12), ("p95_us", 16, 15, 17),
                                         ("p99_us", 21, 20, 22), ("max_us", 65, 30, 100),
                                         ("peak_process_memory_bytes", 10*1048576, 8*1048576, 12*1048576)):
            self.assertEqual(summary[f"median_{metric}"], median)
            self.assertEqual(summary[f"min_{metric}"], low)
            self.assertEqual(summary[f"max_{metric}"], high)
        legacy = RUNNER.summarize([self.legacy], ["pace"], 1)[0]
        self.assertNotIn("median_p95_us", legacy)
        self.assertNotIn("median_peak_process_memory_bytes", legacy)
        self.assertEqual(legacy["median_p99_us"], 20)

    def test_rejects_mixed_sources_schemas_and_incomplete_aggregate(self):
        second = copy.deepcopy(self.record)
        second["trial"] = 2
        second["peak_process_memory"]["source"] = "GetProcessMemoryInfo.PeakWorkingSetSize"
        for records in ([self.record, second], [self.legacy, {**self.record, "trial": 2}],
                        [self.record], [self.record, self.record]):
            with self.subTest(records=records), self.assertRaises(ValueError):
                RUNNER.summarize(records, ["pace"], 2)


class CurrentImageMemoryTests(unittest.TestCase):
    def setUp(self):
        fixture = ExtendedMetricTests()
        fixture.setUp()
        self.config, self.legacy = fixture.config, fixture.record
        self.record = copy.deepcopy(self.legacy)
        self.record["extended_metrics_version"] = 2
        self.record["peak_process_memory"].update(
            source="/proc/self/status.VmHWM_KiB", window=RUNNER.MEMORY_WINDOW, available=True)

    def validate(self, record, **kwargs):
        RUNNER.validate_record(record, "pace", 1, self.config, require_extended=True, **kwargs)

    def unavailable(self):
        record = copy.deepcopy(self.record)
        record["peak_process_memory"].update(bytes=None, source="unavailable", available=False,
                                             unavailable_reason=RUNNER.MEMORY_UNAVAILABLE_REASON)
        return record

    def test_accepts_current_image_providers_with_declared_version(self):
        for source in RUNNER.IMAGE_MEMORY_SOURCES:
            record = copy.deepcopy(self.record)
            record["peak_process_memory"]["source"] = source
            self.validate(record, expected_memory_source=source, expected_metrics_version=2)

    def test_legacy_records_remain_readable_but_cannot_masquerade_as_new(self):
        self.validate(self.legacy, expected_metrics_version=1)
        with self.assertRaises(ValueError):
            self.validate(self.legacy, expected_metrics_version=2)
        for source in RUNNER.LEGACY_MEMORY_SOURCES - RUNNER.IMAGE_MEMORY_SOURCES:
            record = copy.deepcopy(self.record)
            record["peak_process_memory"]["source"] = source
            with self.subTest(source=source), self.assertRaises(ValueError):
                self.validate(record)
        changed = copy.deepcopy(self.record)
        changed["peak_process_memory"]["window"] = RUNNER.LEGACY_MEMORY_WINDOW
        with self.assertRaises(ValueError):
            self.validate(changed)

    def test_unavailable_memory_preserves_latencies_without_fake_aggregate(self):
        record = self.unavailable()
        self.validate(record, expected_memory_source="unavailable", expected_metrics_version=2)
        summary = RUNNER.summarize([record], ["pace"], 1)[0]
        self.assertFalse(summary["peak_process_memory_available"])
        self.assertEqual(summary["peak_process_memory_unavailable_reason"], RUNNER.MEMORY_UNAVAILABLE_REASON)
        self.assertEqual(summary["median_p95_us"], 15)
        self.assertNotIn("median_peak_process_memory_bytes", summary)
        self.assertNotIn("min_peak_process_memory_bytes", summary)
        self.assertNotIn("max_peak_process_memory_bytes", summary)

    def test_available_memory_retains_all_aggregates(self):
        summary = RUNNER.summarize([self.record], ["pace"], 1)[0]
        self.assertTrue(summary["peak_process_memory_available"])
        self.assertEqual(summary["extended_metrics_version"], 2)
        self.assertEqual(summary["peak_process_memory_window"], RUNNER.MEMORY_WINDOW)
        self.assertEqual(summary["median_peak_process_memory_bytes"], 8 * 1048576)

    def test_rejects_ambiguous_or_fabricated_availability(self):
        for field, value in (("bytes", 0), ("bytes", 1234), ("available", True),
                             ("available", 0), ("unavailable_reason", ""),
                             ("unavailable_reason", "estimated")):
            record = self.unavailable()
            record["peak_process_memory"][field] = value
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                self.validate(record)
        for record in (self.record, self.unavailable()):
            for field in ("bytes", "available"):
                changed = copy.deepcopy(record)
                del changed["peak_process_memory"][field]
                with self.subTest(field=field), self.assertRaises(ValueError):
                    self.validate(changed)
        for change in ({"available": False}, {"bytes": None}, {"unavailable_reason": "not measured"}):
            changed = copy.deepcopy(self.record)
            changed["peak_process_memory"].update(change)
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.validate(changed)

    def test_rejects_mixing_versions_or_missing_and_measured_memory(self):
        for other in (self.legacy, self.unavailable()):
            with self.subTest(other=other), self.assertRaises(ValueError):
                RUNNER.summarize([self.record, {**other, "trial": 2}], ["pace"], 2)

    def probe(self, before=4, after=36, unavailable=False):
        memory = self.unavailable()["peak_process_memory"] if unavailable else self.record["peak_process_memory"]
        initial, final = copy.deepcopy(memory), copy.deepcopy(memory)
        if not unavailable:
            initial["bytes"], final["bytes"] = before * 1048576, after * 1048576
        return {"probe": "peak_process_memory", "allocated_bytes": 32 * 1048576,
                "before": initial, "after_release": final}

    def check_probe(self, probes, source="/proc/self/status.VmHWM_KiB"):
        with mock.patch.object(RUNNER.subprocess, "check_output", side_effect=[json.dumps(p) for p in probes]), \
             mock.patch.object(RUNNER, "bytearray", return_value=bytearray(1), create=True):
            return RUNNER.check_memory_provider("pace_bench", {
                "extended_metrics_version": 2, "peak_process_memory_source": source})

    def test_probe_checks_retained_peak_and_rejects_launcher_contamination(self):
        result = self.check_probe([self.probe(), self.probe(before=5, after=37)])
        self.assertEqual(result["status"], "passed")
        self.assertEqual(result["launcher_padding_bytes"], 128 * 1048576)
        for probes in ([self.probe(before=4, after=5)],
                       [self.probe(), self.probe(before=140, after=172)],
                       [self.probe(), self.probe(before=140, after=140)]):
            with self.subTest(probes=probes), self.assertRaises(ValueError):
                self.check_probe(probes)

    def test_probe_preserves_explicit_unavailable_and_rejects_v1(self):
        result = self.check_probe([self.probe(unavailable=True)], source="unavailable")
        self.assertEqual(result["status"], "unavailable")
        self.assertNotIn("large_launcher", result)
        with self.assertRaises(ValueError):
            RUNNER.check_memory_provider("pace_bench", {"extended_metrics_version": 1})

    def test_cli_reports_unavailable_memory_without_losing_timing_results(self):
        record = self.unavailable()
        capabilities = {"backends": ["pace"], "pace_profiling": False,
                        "extended_metrics_version": 2, "peak_process_memory_source": "unavailable"}
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "report.json"
            argv = ["run_benchmarks.py", "--executable", str(RUNNER_PATH), "--output", str(output),
                    "--backends", "pace", "--repeats", "1", "--clients", "4", "--requests", "2000",
                    "--warmup", "200", "--bytes", "64"]
            with mock.patch("sys.argv", argv), \
                 mock.patch.object(RUNNER.subprocess, "check_output", return_value=json.dumps(capabilities)), \
                 mock.patch.object(RUNNER, "command_output", return_value=None), \
                 mock.patch.object(RUNNER, "cpu_model", return_value="synthetic test"), \
                 mock.patch.object(RUNNER.platform, "platform", return_value="synthetic test platform"), \
                 mock.patch.dict(RUNNER.os.environ, {"GITHUB_STEP_SUMMARY": ""}), \
                 mock.patch.object(RUNNER.subprocess, "run", return_value=SimpleNamespace(
                     returncode=0, stdout=json.dumps(record), stderr="")), \
                 contextlib.redirect_stdout(io.StringIO()) as printed:
                self.assertEqual(RUNNER.main(), 0)
            self.assertIn("| pace | n/a | n/a |", printed.getvalue())
            report = json.loads(output.read_text())
            self.assertEqual(report["environment"]["status"], "completed")
            self.assertEqual(report["summary"][0]["median_p95_us"], 15)
            self.assertNotIn("median_peak_process_memory_bytes", report["summary"][0])


class ProfilingComparisonGuardTests(unittest.TestCase):
    def test_profiling_requires_explicit_pace_only_selection(self):
        available = {"backends": ["pace", "asio", "libuv"], "pace_profiling": True}
        self.assertTrue(RUNNER.validate_profiling_mode(available, "pace", False))
        for selection, required in ((None, False), ("pace,asio", False), ("asio", False),
                                    ("pace", True), ("pace,asio,libuv", True)):
            with self.subTest(selection=selection, required=required), self.assertRaises(ValueError):
                RUNNER.validate_profiling_mode(available, selection, required)

    def test_normal_and_legacy_binaries_remain_eligible_for_comparison(self):
        for available in ({"pace_profiling": False}, {}):
            self.assertFalse(RUNNER.validate_profiling_mode(available, None, True))

    def test_rejects_non_boolean_capability(self):
        for value in (1, "true", None):
            with self.subTest(value=value), self.assertRaises(ValueError):
                RUNNER.validate_profiling_mode({"pace_profiling": value}, "pace", False)

    def test_cli_rejects_instrumented_comparison_before_running_trials(self):
        capabilities = json.dumps({"backends": ["pace", "asio", "libuv"], "pace_profiling": True})
        with mock.patch("sys.argv", ["run_benchmarks.py", "--executable", str(RUNNER_PATH), "--require-all"]), \
             mock.patch.object(RUNNER.subprocess, "check_output", return_value=capabilities), \
             mock.patch.object(RUNNER.subprocess, "run") as run, \
             contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as stopped:
            RUNNER.main()
        self.assertEqual(stopped.exception.code, 2)
        run.assert_not_called()


class ProfileSummaryTests(unittest.TestCase):
    def setUp(self):
        record_tests = BenchmarkRecordValidationTests()
        record_tests.setUp()
        self.report = {
            "environment": {
                "status": "completed", "measurement_kind": "instrumented_diagnostic",
                "fair_backend_comparison": False, "profile_window": RUNNER.PROFILE_WINDOW,
                "configuration": {**vars(record_tests.config), "repeats": 2, "backends": "pace"},
            },
            "runs": [record_tests.diagnostic_record(), record_tests.diagnostic_record()],
        }
        self.report["runs"][1]["trial"] = 2
        stages = self.report["runs"][1]["pace_profile"]["stages"]
        stages[0].update(inclusive_ns=2000, exclusive_ns=400)
        stages[1].update(calls=40, inclusive_ns=1600, exclusive_ns=1600)
        for record in self.report["runs"]:
            record["pace_profile"]["stages"].append(
                {"name": "send", "calls": 0, "inclusive_ns": 0, "exclusive_ns": 0})

    def test_aggregates_per_trial_values_and_preserves_stage_spread(self):
        summary = PROFILE.summarize(self.report)
        rows = {row["stage"]: row for row in summary["stages"]}
        self.assertEqual(summary["trials"], 2)
        self.assertEqual(rows["recv"]["median_calls"], 30)
        self.assertEqual(rows["recv"]["median_exclusive_ns"], 1250)
        self.assertEqual(rows["recv"]["min_exclusive_ns"], 900)
        self.assertEqual(rows["recv"]["max_exclusive_ns"], 1600)
        self.assertEqual(rows["recv"]["median_exclusive_share_percent"], 85)
        self.assertEqual(rows["recv"]["median_inclusive_ns_per_call"], 42.5)
        self.assertIsNone(rows["send"]["median_inclusive_ns_per_call"])
        self.assertIn("not CPU sampling", PROFILE.markdown(summary))

    def test_rejects_failed_normal_or_mixed_reports(self):
        for changes in ({"status": "failed"}, {"measurement_kind": "uninstrumented_benchmark"},
                        {"fair_backend_comparison": True}, {"profile_window": "steady state"}):
            report = copy.deepcopy(self.report)
            report["environment"].update(changes)
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                PROFILE.summarize(report)
        for value in (None, [], {}, {"environment": None}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                PROFILE.summarize(value)
        self.report["environment"]["configuration"]["backends"] = "pace,asio"
        with self.assertRaises(ValueError):
            PROFILE.summarize(self.report)

    def test_requires_complete_consistent_trial_set(self):
        bad_reports = []
        for count in (0, 1, 3):
            report = copy.deepcopy(self.report)
            report["environment"]["configuration"]["repeats"] = count
            bad_reports.append(report)
        report = copy.deepcopy(self.report)
        report["runs"][1]["trial"] = 1
        bad_reports.append(report)
        report = copy.deepcopy(self.report)
        report["runs"][1]["pace_profile"]["stages"].pop()
        bad_reports.append(report)
        report = copy.deepcopy(self.report)
        report["runs"][1]["pace_profile"]["stages"][1]["exclusive_ns"] -= 1
        bad_reports.append(report)
        for report in bad_reports:
            with self.subTest(report=report), self.assertRaises(ValueError):
                PROFILE.summarize(report)

    def test_cli_refuses_to_overwrite_raw_evidence(self):
        with mock.patch("sys.argv", ["run_profile.py", "--input", "profile.json", "--output", "profile.md"]), \
             contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as stopped:
            PROFILE.main()
        self.assertEqual(stopped.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
