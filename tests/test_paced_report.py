"""Exercise the report validation and arithmetic with a tiny synthetic load."""
import gzip
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


spec = importlib.util.spec_from_file_location(
    "report_paced_matrix", Path(__file__).resolve().parents[1] / "scripts/report_paced_matrix.py"
)
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)


def sample():
    total = 1200
    return {
        "scenario": "proxy_site", "trial": 1, "workers": 1, "backend": "paced-epoll", "validated": True,
        "errors": 0, "payload_bytes": 4096, "connections": 32,
        "cpu_affinity": {"frontend": [0], "origins": [[4, 5], [6, 7]], "load": [8, 9, 10, 11]},
        "origin_worker_backends": [["epoll", "epoll"], ["epoll", "epoll"]],
        "origin_cpu_seconds": [12., 24.], "frontend_descriptors": {"epoll_fds": 1, "io_uring_fds": 0},
        "resource_measurement": {"valid": True}, "server_cpu_seconds": 3.0,
        "server_process_high_water_rss_bytes": 2**21, "completed_requests": total, "elapsed_seconds": 30.,
        "requests_per_second": 40., "offered_requests_per_second": None, "p50_us": 123, "p95_us": 234,
        "p99_us": 300, "response_header_bytes": 172.,
        "clients": [{"completed_requests": 300, "elapsed_seconds": 30.,
                     "client_cpu_seconds": 3., "validated": True, "payload_bytes": 4096,
                     "connections": 8, "header_bytes": 172 * 300} for _ in range(4)],
        "origin_requests_including_warmup": [3800, 3800], "origin_connections_including_warmup": [38, 38],
        "upstream_reuse_including_warmup": .99,
    }


def synthetic_case(spec, repeats=5, seconds=30):
    scenario, peers, size, connections, workers, rate = spec
    workload = dict(detailed=True, seconds=seconds, warmup=200, repeats=repeats, load_processes=4,
                    scenarios=scenario, backends=",".join(peers), workers=",".join(map(str, workers)),
                    bytes=size, connections=connections, rate=rate)
    rows = []
    count = (rate or 40) * seconds
    requests = (count + 200 * connections) // 2
    for n in workers:
        for index in range(repeats):
            shift = index % len(peers)
            for backend in peers[shift:] + peers[:shift]:
                row = sample()
                row.update(scenario=scenario, trial=index + 1, workers=n, backend=backend, payload_bytes=size,
                           connections=connections, elapsed_seconds=seconds, completed_requests=count,
                           requests_per_second=count / seconds, offered_requests_per_second=rate or None,
                           server_worker_backends=[backend] * n, p99_us=300 + index,
                           frontend_descriptors={backend.split("-")[-1] + "_fds": n},
                           origin_cpu_seconds=[seconds / 2, seconds], origin_requests_including_warmup=[requests] * 2,
                           upstream_reuse_including_warmup=1 - 38 / requests)
                row["cpu_affinity"]["frontend"] = list(range(n))
                for client in row["clients"]:
                    client.update(connections=connections // 4, elapsed_seconds=seconds, payload_bytes=size,
                                  completed_requests=count // 4, header_bytes=count // 4 * 172)
                rows.append(row)
    return dict(schema=3, workload=workload, trials=rows)


def synthetic_matrix(focused=False):
    sha = "a" * 64
    return dict(schema=1, environment=dict(
        platform="Linux-test-x86_64", compiler="test", nginx="nginx/test", runner_sha256=sha,
        source_sha256=dict.fromkeys(report.SOURCES | {"xmake.lua", "src/http1/http1.cpp"}, sha),
        binary_sha256=dict.fromkeys(("pace", "load", "paced", "pingora", "nginx"), sha)),
        preflight={name: synthetic_case(spec, 1, 3) for name, spec in report.preflight(focused)},
        cases={name: synthetic_case(spec) for name, spec in report.cases(focused)}, rechecks={})


class GatewayReport(unittest.TestCase):
    @unittest.skipUnless(os.name == "posix", "the Linux launcher uses a POSIX shell")
    def test_launcher_keeps_quick_and_extended_runs_opt_in(self):
        script = report.ROOT / "benchmarks/run_paced_matrix.sh"
        # Capture the launcher's arguments without starting servers or load generators.
        trace = r'python3() { printf "%s\n" "$@" END; }; file=$1; shift; . "$file"'

        def jobs(*scope):
            with tempfile.TemporaryDirectory() as work:
                result = subprocess.check_output(
                    ["sh", "-c", trace, "sh", script, "bin", "results", *scope], cwd=work, text=True)
            output = []
            for chunk in result.split("END\n")[:-1]:
                tokens = chunk.splitlines()
                args = {k: v for k, v in zip(tokens, tokens[1:]) if k.startswith("--")}
                output.append((Path(args["--output"]).stem, args["--backends"], args.get("--workers", "1,4"),
                               args["--connections"], args["--bytes"], args["--seconds"], args["--repeats"]))
            return output

        self.assertEqual(jobs("--quick"), [("quick", ",".join(report.FOCUSED), "4", "32", "4096", "5", "3")])
        for scope, focused in [((), True), (("--focused",), True), (("--full",), False)]:
            expected = []
            for name, (_, peers, size, connections, workers, _) in [*report.preflight(focused), *report.cases(focused)]:
                duration = ("3", "1") if name.startswith("headroom") else ("30", "5")
                expected.append((name, ",".join(peers), ",".join(map(str, workers)),
                                 str(connections), str(size), *duration))
            self.assertEqual(jobs(*scope), expected)

    def test_focused_cases_do_not_silently_mix_with_full_runs(self):
        raw = synthetic_matrix(True)
        table, reviews = report.render(raw, True)
        self.assertIn("All 80 trials", table)
        self.assertNotIn("Configuration overhead", table)
        self.assertEqual(reviews, [])
        page = report.explorer(raw, True)
        self.assertIn("Linux x86_64", page)
        groups = json.loads(page.split('id="measurements">', 1)[1].split("</script>", 1)[0])
        self.assertEqual([(g["size"], g["workers"], g["connections"]) for g in groups],
                         [(4096, 1, 32), (4096, 4, 32), (4096, 4, 256), (65536, 4, 32)])
        self.assertTrue(all(tuple(g["series"]) == report.FOCUSED for g in groups))
        with self.assertRaisesRegex(ValueError, "matrix cases"):
            report.render(raw)
        raw["environment"]["source_sha256"].pop("xmake.lua")
        with self.assertRaisesRegex(ValueError, "source"):
            report.render(raw, True)

    def test_response_comparison_requires_balanced_order_and_distinct_builds(self):
        path = Path(__file__).resolve().parents[1] / "benchmarks/gateway_profiles/compare_forwarding.py"
        module = importlib.util.spec_from_file_location("compare_forwarding", path)
        paired = importlib.util.module_from_spec(module)
        module.loader.exec_module(paired)
        hashes = dict.fromkeys(("before", "after", "pace", "load", "runner", "comparison"), "a" * 64)
        hashes["after"] = "b" * 64
        data = dict(plan=dict(platform="Linux-test", seconds=30, repeats=6, sha256=hashes), trials=[])
        for size, workers, connections, backend, index, variant in paired.sequence(6):
            case = synthetic_case(("proxy_site", [backend], size, connections, [workers], 0), repeats=6)
            data["trials"].append(case["trials"][index - 1] | dict(variant=variant))
        self.assertEqual([r["variant"] for r in data["trials"][:4]], ["before", "after", "after", "before"])
        self.assertIn("144 trials", paired.render(data))
        selected = dict(plan=data["plan"] | {"focused": True}, trials=[
            r for r in data["trials"] if (r["payload_bytes"], r["workers"], r["connections"]) == (65536, 4, 32)])
        self.assertIn("24 trials", paired.render(selected, focused=True))
        with self.assertRaisesRegex(ValueError, "selection"):
            paired.render(selected)
        with self.assertRaisesRegex(ValueError, "measurement settings"):
            paired.render(data, preview=True)
        hashes["after"] = hashes["before"]
        with self.assertRaisesRegex(ValueError, "identical"):
            paired.render(data)
        hashes["after"] = "b" * 64
        data["trials"][2]["variant"] = "before"
        with self.assertRaisesRegex(ValueError, "out-of-order"):
            paired.render(data)

    def test_table_and_chart_agree_and_preserve_trial_ranges(self):
        raw = synthetic_matrix()
        table, flagged = report.render(raw)
        self.assertEqual(flagged, [])
        self.assertIn("All 680 trials", table)
        page = report.explorer(raw)
        groups = json.loads(page.split('id="measurements">', 1)[1].split("</script>", 1)[0])
        self.assertEqual(len(groups), 28)
        self.assertEqual({g["mode"] for g in groups}, {"proxy_site", "proxy_fixed", "scheduled", "buffering"})
        for group in groups:
            for row in group["series"].values():
                self.assertEqual([row["p99min"], row["p99"], row["p99max"]], [300, 302, 304])
                self.assertEqual(row["rps"], group["rate"] or 40)
        raw["environment"]["source_sha256"].pop("benchmarks/http_load.cpp")
        with self.assertRaisesRegex(ValueError, "source"):
            report.render(raw)

    def check(self, data, rate=0):
        report.validate_trial(data, "proxy_site", "paced-epoll", 1, 1, 4096, 32, rate)

    def test_inputs_and_units(self):
        data = sample()
        self.check(data)
        summary = report.stats([data])
        self.assertEqual(summary["cpu"], 2500.)
        self.assertEqual(summary["headers"], 172.)
        self.assertEqual(summary["rss"], 2.)
        self.assertEqual(summary["origin"], 40.)
        self.assertEqual(summary["load"], 10.)
        self.assertEqual(summary["reuse"], 99.)
        self.assertEqual(summary["skew"], 0.)

    def test_rejects_incomplete_measurements(self):
        for field, value in [("payload_bytes", 0), ("connections", 8), ("trial", 2), ("errors", 1),
                             ("elapsed_seconds", 29.9), ("p99_us", 100), ("response_header_bytes", 1),
                             ("origin_requests_including_warmup", [600, 600]), ("origin_cpu_seconds", [1, 0]),
                             ("frontend_descriptors", {"epoll_fds": 0}), ("resource_measurement", {"valid": False})]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.check(sample() | {field: value})
        with self.assertRaises(ValueError):
            self.check(sample() | {"offered_requests_per_second": 41}, rate=41)
        self.check(sample() | {"offered_requests_per_second": 40}, rate=40)

    def test_flags_use_medians_and_expose_paired_exceptions(self):
        apps = [sample() for _ in range(5)]
        peers = [sample() | {"requests_per_second": rps, "p99_us": tail}
                 for rps, tail in ((37, 333), (39, 338), (41, 450), (42, 291), (40, 283))]
        delta = report.delta(peers, apps)
        self.assertEqual(delta["rps"], 0)
        self.assertAlmostEqual(delta["p99"], 11)
        self.assertEqual((delta["slow"], delta["tail"]), (1, 3))

    def test_compression_and_scope(self):
        cases = dict(report.cases())
        self.assertEqual(len(cases), 15)
        self.assertEqual(sum(5 * len(case[1]) * len(case[4]) for case in cases.values()), 680)
        data = sample()
        self.assertEqual(report.pack(data), report.pack(data))
        self.assertEqual(json.loads(gzip.decompress(report.pack(data))), data)

    def test_followup_rotates_order_and_preserves_the_environment(self):
        flagged = [("proxy_site-4096-32", 1, "epoll")]
        [(name, expected)] = report.rechecks(flagged)
        peers = ("paced-epoll", "app-epoll")
        self.assertEqual(expected, ("proxy_site", peers, 4096, 32, (1,), 0))
        case = {"schema": 3, "environment": {"build": 1}, "workload": {
            "source": "/home/user/pace", "output": "/home/user/run.json", "pace": "/home/user/pace/bin/app",
            "seconds": 30, "warmup": 200, "repeats": 6, "detailed": True, "load_processes": 4,
            "bytes": 4096, "workers": "1", "connections": 32, "scenarios": "proxy_site",
            "backends": ",".join(peers), "rate": 0},
            "trials": [sample() | {"trial": n + 1, "backend": b} for n in range(6)
                       for b in (peers if n % 2 == 0 else peers[::-1])]}
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / (name + ".json")
            path.write_text(json.dumps(case))
            raw = {}
            normalized = report.read_case(path, raw, expected, repeats=6)
            self.assertNotIn("/home/user", json.dumps(normalized))
            self.assertEqual(normalized["workload"]["pace"], "$PACE/bin/app")
            raw["rechecks"] = {name: normalized}
            self.assertIn("0/6", "\n".join(report.render_rechecks(raw, flagged)))
            with self.assertRaises(ValueError):
                report.read_case(path, {"environment": {"build": 2}}, expected, repeats=6)
            with self.assertRaises(ValueError):
                report.render_rechecks(raw, [])
            normalized["trials"][2]["backend"] = peers[0]
            with self.assertRaises(ValueError):
                report.render_rechecks(raw, flagged)
