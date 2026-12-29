"""Validate archived controlled-load client accounting and table generation."""
from copy import deepcopy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import report_paced_profiles as report
sys.path.pop(0)


def counts(n, connections):
    return {"requests": n, "connections": connections}


def sample(job, seconds=30):
    name, backend, workers, index = job
    settings = report.PROFILES[name]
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
    def test_run_groups_and_rotation(self):
        jobs = list(report.sequence(report.PROFILES, [1, 4], 5))
        self.assertEqual(len(jobs), 330)
        self.assertEqual(len(set(jobs)), 330)
        self.assertEqual(jobs[0], ("plain", "epoll", 1, 1))
        self.assertEqual(jobs[4], ("plain", "io_uring", 1, 2))
        self.assertNotIn("pingora", report.backend_list("proxy_cached"))
        self.assertIn("pingora", report.backend_list("h2"))
        self.assertIn("pingora", report.backend_list("tls"))
        self.assertIn("pingora", report.backend_list("upload"))
        plan = dict(local=False, workers=[1, 4], seconds=30, repeats=5, profiles=list(report.PROFILES),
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
                       trials=[sample(j, 20) for j in report.sequence(report.PROFILES, [4], 3)])
        self.assertIn("99 trials", report.render(focused))
        self.assertIn("3 trials of 20 s", report.render(focused))
        repeat = dict(plan=focused["plan"] | dict(profiles=["h2"]),
                      trials=[sample(j, 20) for j in report.sequence(["h2"], [4], 3)])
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

    def test_persistent_profile_checks_each_client_and_latency(self):
        job = ("persistent", "epoll", 4, 1)
        row = sample(job, 10)
        report.validate_trial(row, job, 10)
        for key, value in (("dials", 129), ("completed", 129), ("seconds", 9.9)):
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "incorrect client counters"):
                bad = deepcopy(row)
                bad["clients"][-1][key] = value
                report.validate_trial(bad, job, 10)
        with self.assertRaisesRegex(ValueError, "unordered service percentiles"):
            row["service_us"]["p99"] = 175
            report.validate_trial(row, job, 10)

    def test_cache_uses_measured_origin_delta(self):
        start = [counts(1, 1), counts(2, 1)]
        end = [counts(5, 1), counts(3, 2)]
        hits = report.check_counts("proxy_cached", report.DEFAULT, 20, start, end)
        self.assertEqual(hits, .75)
        rows = [dict(origin_warmup=start, origin_totals=end, proxy_hit_rate=hits, completed=20)]
        self.assertEqual(report.upstream(rows), ("80.0000", "75.0000"))
        with self.assertRaises(ValueError):
            report.check_counts("plain", report.DEFAULT, 5, start, end)
        with self.assertRaises(ValueError):
            report.check_counts("proxy_cached", report.DEFAULT, 20, start, [counts(1, 2), counts(5, 1)])
