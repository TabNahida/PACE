"""The CI matrix must never credit an absent, duplicate or mislabelled QUIC result."""

from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock


SPEC = importlib.util.spec_from_file_location(
    "quic_report", Path(__file__).resolve().parent / "interop" / "quic" / "report.py"
)
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


class QuicReportTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def write_pair(self, peer, role, cases, verdict="succeeded"):
        path = self.root / f"qir-{peer}-pace-{role}" / "result.json"
        path.parent.mkdir(exist_ok=True)
        data = {
            "clients": ["pace" if role == "client" else peer],
            "servers": [peer if role == "client" else "pace"],
            "results": [[{"name": case, "result": verdict} for case in cases]],
        }
        path.write_text(json.dumps(data), encoding="utf-8")
        return path

    def report(self, suite):
        args = ["report.py", str(self.root), "--suite", suite, "--revision", "deadbeef", "--run", "12", "--attempt", "2"]
        output = io.StringIO()
        with mock.patch.object(sys, "argv", args), redirect_stdout(output), redirect_stderr(io.StringIO()):
            code = REPORT.main()
        return code, output.getvalue()

    def test_smoke_uses_six_verdicts_and_preserves_direction(self):
        for peer in REPORT.PEERS[:3]:
            for role in REPORT.ROLES:
                self.write_pair(peer, role, ["http3"])
        self.write_pair("ngtcp2", "client", ["http3"], "failed")
        self.write_pair("quiche", "server", ["http3"], "unsupported")
        code, doc = self.report("http3")
        self.assertEqual(code, 0)
        self.assertIn("4 of 6 passed** · 1 failed · 1 unsupported · 0 missing", doc)
        self.assertIn("| `http3` | ✓ / ✓ | ✗ / ✓ | ✓ / — |", doc)
        self.assertIn("actions/runs/12/attempts/2", doc)
        self.assertNotIn("picoquic", doc)

    def test_full_run_and_partial_results(self):
        for peer in REPORT.PEERS:
            for role in REPORT.ROLES:
                self.write_pair(peer, role, REPORT.CASES)
        code, doc = self.report("full")
        self.assertEqual(code, 0)
        self.assertIn("220 of 220 passed", doc)
        self.write_pair("quiche", "server", ["http3"])
        (self.root / "qir-picoquic-pace-client" / "result.json").unlink()
        code, doc = self.report("full")
        self.assertEqual(code, 1)
        self.assertIn("177 of 220 passed", doc)
        self.assertIn("43 missing", doc)
        self.assertIn("22 / 1 | 22 / 22 | 0 / 22", doc)

    def test_bad_pair_is_not_counted(self):
        self.write_pair("quiche", "client", ["http3", "http3"])
        self.write_pair("ngtcp2", "server", ["http3"], "unknown")
        self.write_pair("quic-go", "server", ["transfer"])
        self.write_pair("ngtcp2", "client", ["http3"]).write_text("{", encoding="utf-8")
        path = self.write_pair("quic-go", "client", ["http3"])
        path.write_text(path.read_text(encoding="utf-8").replace("quic-go", "quiche"), encoding="utf-8")
        code, doc = self.report("http3")
        self.assertEqual(code, 1)
        self.assertIn("0 of 6 passed", doc)
        self.assertIn("6 missing", doc)
