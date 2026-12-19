"""Validate offline browser measurements without Playwright or any network access."""
import importlib.util
from pathlib import Path
import unittest

SPEC = importlib.util.spec_from_file_location(
    "report_webrtc", Path(__file__).resolve().parents[1] / "scripts/report_webrtc.py"
)
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


def sample():
    base = dict(browser="chromium", version="161.0.0.1", trial=1, profiles=False, backend="epoll",
                local="srflx", remote="prflx", mdns=0, mdns_lookups=0)
    timings = dict(websocket=1, signaled=50, ice=120, dtls=130, dcep=150, restart=155, restarted=250,
                   offline=251, transfer=300)
    passed = dict(base, offer="browser-offer", ok=True, phase="complete", restart="relay", restart_remote="srflx",
                  restart_mdns=0, restart_lookups=0, retransmissions=3, elapsed_ms=timings)
    failed = dict(base, offer="pace-offer", ok=False, phase="restart", elapsed_ms={"restart": 190})
    return {"schema": 1, "attempts": [passed, failed]}


class BrowserMeasurements(unittest.TestCase):
    def test_historical_failures_use_the_last_confirmed_stage(self):
        attempt = {"phase": "dtls", "elapsed_ms": {"ice": 150}}
        self.assertEqual(REPORT.failure_stage(attempt), "ice")
        self.assertEqual(REPORT.failure_stage(dict(attempt, backend="epoll")), "dtls")
        self.assertEqual(attempt["phase"], "dtls")
        data = sample()
        attempt = data["attempts"][1]
        attempt.update(phase="transfer", elapsed_ms={"restart": 190, "offline": 19190})
        self.assertIn("restart × 1", "\n".join(REPORT.table(Path("nat.json"), data)))
        self.assertEqual(attempt["phase"], "transfer")
        attempt["elapsed_ms"]["restarted"] = 310
        self.assertEqual(REPORT.failure_stage(attempt), "transfer")

    def test_restart_counts_only_the_final_path_and_preserves_failures(self):
        text = "\n".join(REPORT.table(Path("nat.json"), sample()))
        self.assertIn("0 direct and 1 relayed successes. 1 failed.", text)
        self.assertIn("srflx/prflx → relay/srflx × 1", text)
        self.assertIn("95.0 | 300.0 | 3", text)
        self.assertIn("restart × 1", text)
        data = sample()
        data["attempts"][0].update(restart="host", restart_remote="relay")
        self.assertIn("0 direct and 1 relayed successes", "\n".join(REPORT.table(Path("nat.json"), data)))

    def test_missing_direction_duplicate_and_invalid_observations(self):
        for changes in [{"offer": "pace-offer"}, {"trial": 2}, {"version": "not a version"},
                        {"url": "never retained"}, {"backend": "kqueue"}, {"local": "unknown"},
                        {"phase": "ice"}, {"mdns": 1}, {"restart_lookups": -1}, {"retransmissions": -1}]:
            data = sample()
            data["attempts"][0].update(changes)
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                REPORT.validate(data)
        for changes in [{"ice": float("nan")}, {"restarted": 120}, {"unexpected": 1}, {"offline": 301}]:
            data = sample()
            data["attempts"][0]["elapsed_ms"].update(changes)
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                REPORT.validate(data)
