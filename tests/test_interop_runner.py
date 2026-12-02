"""Check that h3spec's summary is interpreted independently of terminal colors."""

import importlib.util
from pathlib import Path
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "interop_runner", Path(__file__).resolve().parent / "interop" / "run_interop.py"
)
RUNNER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(RUNNER)


class H3specSummaryTests(unittest.TestCase):
    def check_summary(self, exit_code, summary):
        output = f"Finished in 0.31 seconds\n\x1b[32m{summary}\x1b[0m\n"
        with mock.patch.object(RUNNER, "tool", return_value="h3spec"), mock.patch.object(
            RUNNER, "run", return_value=(exit_code, output, "")
        ):
            return RUNNER.suite_h3spec({"h3": 443})

    def test_accepts_colored_success(self):
        self.assertEqual(self.check_summary(0, "42 examples, 0 failures"), {"examples": 42})

    def test_rejects_incomplete_or_failed_runs(self):
        for code, summary in (
            (0, "41 examples, 0 failures"),
            (0, "42 examples, 0 failures, 1 pending"),
            (0, "42 examples, 1 failure"),
            (1, "42 examples, 0 failures"),
        ):
            with self.subTest(code=code, summary=summary), self.assertRaises(AssertionError):
                self.check_summary(code, summary)
