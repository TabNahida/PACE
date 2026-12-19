"""Validate controlled-load client accounting, server configuration and table generation."""
from copy import deepcopy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import report_paced_profiles as report
import run_paced_profiles as runner
sys.path.pop(0)


def counts(n, connections):
    return {"requests": n, "connections": connections}


def sample(job, seconds=30):
    name, backend, workers, index = job
    settings = runner.PROFILES[name]
    warm = settings["connections"] * settings["streams"]
    per_client = warm * seconds * 1000 // settings["period_ms"]
    cached = name == "proxy_cached"
    usage = {role: {"cpu_seconds": .3, "peak_rss_bytes": 8 << 20, "processes": 1}
             for role in ("frontend", "client0", "client1", "client2", "client3", "origin0", "origin1")}
    if backend == "nginx":
        usage["frontend"]["processes"] += workers
    start = [counts(2 * warm, 1)] * 2
    end = [counts(2 * (warm + per_client), 2)] * 2
    if cached:
        start = end = [counts(1, 1), counts(0, 0)]
    if name.startswith("static"):
        start = end = []
        del usage["origin0"], usage["origin1"]
    return {"profile": name, "frontend": backend, "workers": workers, "trial": index,
            "settings": settings, "elapsed": float(seconds), "validated": True, "errors": 0,
            "dials": 4 * settings["connections"], "completed": 4 * per_client,
            "origin_warmup": start, "origin_totals": end, "proxy_hit_rate": 1.0 if cached else None,
            "clients": [dict(completed=per_client, dials=settings["connections"], seconds=seconds) for _ in range(4)],
            "usage": usage, "descriptors": {backend + "_fds": workers} if backend in ("epoll", "io_uring") else None,
            "service_us": dict(p50=120, p95=200, p99=270), "scheduled_us": dict(p50=150, p95=250, p99=340)}


class ControlledProfiles(unittest.TestCase):
    def test_short_defaults_allow_an_explicit_extended_run(self):
        flags = ["--paced", "paced", "--traffic", "traffic", "--output", "stats.json", "--local"]
        args = runner.arguments(flags)
        self.assertEqual((args.workers, args.seconds, args.repeats), ([4], 20, 3))
        args = runner.arguments(flags + ["--workers", "1", "4", "--seconds", "30", "--repeats", "5"])
        self.assertEqual((args.workers, args.seconds, args.repeats), ([1, 4], 30, 5))

    def test_run_groups_and_rotation(self):
        jobs = list(runner.sequence(runner.PROFILES, [1, 4], 5, False))
        self.assertEqual(len(jobs), 330)
        self.assertEqual(len(set(jobs)), 330)
        self.assertEqual(jobs[0], ("plain", "epoll", 1, 1))
        self.assertEqual(jobs[4], ("plain", "io_uring", 1, 2))
        self.assertNotIn("pingora", runner.backend_list("proxy_cached"))
        self.assertIn("pingora", runner.backend_list("h2"))
        self.assertIn("pingora", runner.backend_list("tls"))
        self.assertIn("pingora", runner.backend_list("upload"))
        plan = dict(local=False, workers=[1, 4], seconds=30, repeats=5, profiles=list(runner.PROFILES),
                    platform="Linux-x", go_version="go1.26", clock_ticks_per_second=100,
                    sha256={k: "a" * 64 for k in ("paced", "nginx", "pingora", "traffic", "runner", "load_source", "shared")},
                    paced=dict(features=["http1", "tls", "http2", "io_uring"]),
                    affinity=dict(frontend=[0, 1, 2, 3], origins=[[4, 5], [6, 7]], clients=[8, 9, 10, 11]))
        data = {"plan": plan, "trials": [sample(job) for job in jobs]}
        table = report.render(data)
        self.assertIn("330 trials", table)
        self.assertIn("512 connections, 51.2 scheduled", table)
        self.assertIn("| 120 | 200 | 270 | 340 | 2.50 | 8.00 | 99.9983 | — |", table)
        self.assertIn("| — | 100.0000 |", table)
        focused = dict(plan=plan | dict(workers=[4], seconds=20, repeats=3),
                       trials=[sample(j, 20) for j in runner.sequence(runner.PROFILES, [4], 3, False)])
        self.assertIn("99 trials", report.render(focused))
        self.assertIn("3 trials of 20 s", report.render(focused))
        repeat = dict(plan=focused["plan"] | dict(profiles=["h2"]),
                      trials=[sample(j, 20) for j in runner.sequence(["h2"], [4], 3, False)])
        measured = focused | dict(h2_recheck=repeat)
        with self.assertRaisesRegex(ValueError, "same paced executable"):
            report.validate(measured)
        repeat["plan"]["sha256"] = plan["sha256"] | {"paced": "b" * 64}
        for row in repeat["trials"]:
            row["service_us"]["p99"] = 235
        table = report.render(measured)
        self.assertIn("12 additional trials", table)
        self.assertEqual(table.count("270 → 235"), 4)
        self.assertIn("99 trials", table)
        repeat["plan"]["sha256"]["traffic"] = "c" * 64
        with self.assertRaisesRegex(ValueError, "other binaries"):
            report.validate(measured)
        repeat["plan"]["sha256"]["traffic"] = "a" * 64
        repeat["trials"].pop()
        with self.assertRaisesRegex(ValueError, "wrong trial count"):
            report.validate(measured)
        with self.assertRaisesRegex(ValueError, "incomplete Linux plan"):
            report.validate(dict(plan=focused["plan"] | dict(repeats=1), trials=focused["trials"]))
        data["trials"].pop()
        with self.assertRaises(ValueError):
            report.validate(data)

    def test_pingora_tls_mode_uses_the_same_certificate_as_paced(self):
        base = ["peer", 1000, 4, 2000, 3000]
        for protocol, suffix in [("http", []), ("https", ["--tls"]), ("h2", ["--h2"])]:
            command = runner.pingora_command("peer", 1000, 4, [2000, 3000], protocol)
            files = [runner.CERTS / "localhost.pem", runner.CERTS / "localhost-key.pem"] if suffix else []
            self.assertEqual(command, base + suffix + files)

    def test_reject_invalid_trials(self):
        job = ("h2", "epoll", 1, 1)
        row = sample(job)
        report.validate_trial(row, job, 30)
        for key, value in (("dials", 8), ("elapsed", 29.9), ("completed", 1), ("errors", 1),
                           ("origin_totals", [counts(5, 6), counts(1, 1)]), ("origin_warmup", []),
                           ("scheduled_us", dict(p50=100, p95=500, p99=500)),
                           ("proxy_hit_rate", 1), ("descriptors", {"epoll_fds": 0}), ("usage", {})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                report.validate_trial(row | {key: value}, job, 30)

    def test_percentiles_merge_histograms_and_reject_reconnects(self):
        settings = runner.PROFILES["persistent"]
        clients = [dict(completed=128, seconds=10, dials=128, service_us={"50": 128}, scheduled_us={"90": 128})
                   for _ in range(4)]
        clients[2].update(service_us={"50": 120, "100": 8}, scheduled_us={"90": 120, "200": 8})
        result = runner.summarize(deepcopy(clients), 10, settings)
        self.assertEqual(result["completed"], 512)
        self.assertEqual(result["service_us"], dict(p50=50, p95=50, p99=100))
        self.assertEqual(result["scheduled_us"], dict(p50=90, p95=90, p99=200))
        for key, value in (("dials", 129), ("completed", 129), ("seconds", 9.9), ("service_us", {"1": 1})):
            with self.subTest(key=key), self.assertRaises(ValueError):
                bad = deepcopy(clients)
                bad[-1][key] = value
                runner.summarize(bad, 10, settings)

    def test_cache_uses_measured_origin_delta(self):
        start = [counts(1, 1), counts(2, 1)]
        end = [counts(5, 1), counts(3, 2)]
        hits = runner.check_counts("proxy_cached", runner.DEFAULT, 20, start, end)
        self.assertEqual(hits, .75)
        rows = [dict(origin_warmup=start, origin_totals=end, proxy_hit_rate=hits, completed=20)]
        self.assertEqual(report.upstream(rows), ("80.0000", "75.0000"))
        with self.assertRaises(ValueError):
            runner.check_counts("plain", runner.DEFAULT, 5, start, end)
        with self.assertRaises(ValueError):
            runner.check_counts("proxy_cached", runner.DEFAULT, 20, start, [counts(1, 2), counts(5, 1)])

    def test_servers_select_equivalent_routing_and_explicit_cache(self):
        for name in runner.PROFILES:
            origins = [] if name.startswith("static") else [8010, 8011]
            paced, nginx = runner.servers(name, Path("work"), 8888, 4, origins)
            self.assertIn('hosts = ["localhost"]', paced)
            self.assertIn("server_name localhost;", nginx)
            self.assertIn("default_server reuseport; return 404;", nginx)
            self.assertEqual("ssl_protocols TLSv1.3;" in nginx, name in ("tls", "h2"))
            self.assertEqual("http2 on;" in nginx, name == "h2")
            self.assertEqual("[tls]" in paced, name in ("tls", "h2"))
            self.assertEqual("proxy_request_buffering off;" in nginx, name == "upload")
            self.assertEqual("cache_bytes" in paced, name.endswith("_cached"))
            self.assertEqual("open_file_cache " in nginx, name == "static_cached")
            self.assertEqual("proxy_cache responses;" in nginx, name == "proxy_cached")
