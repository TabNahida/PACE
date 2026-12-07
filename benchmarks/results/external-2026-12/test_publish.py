import csv
import json
from pathlib import Path
import tempfile
import unittest

import publish


class Publication(unittest.TestCase):
    def test_retry_replaces_all_peers_and_keeps_first_attempt(self):
        def attempt(directory, case, samples):
            fixture = directory / case
            fixture.mkdir(parents=True)
            (fixture / "command").write_text("/home/test/pace-bench/compare/build/results/run-abc/body\n")
            (directory / "manifest.json").write_text("{}\n")
            (directory / "trials.jsonl").write_text("".join(json.dumps(dict(case=[case], trial=1, **row)) + "\n"
                                                          for row in samples))

        with tempfile.TemporaryDirectory() as tmp:
            source, raw = Path(tmp, "fetched"), Path(tmp, "published")
            attempt(source / "h3", "example", [dict(peer="pace", requests_per_s=20), dict(peer="h2o", error="timeout")])
            attempt(source / "retries/h3/example", "example",
                    [dict(peer="pace", requests_per_s=10), dict(peer="h2o", requests_per_s=12)])
            publish.publish(source, raw)
            with (raw / "h3/summary.csv").open() as stream:
                medians = {row["peer"]: float(row["median"]) for row in csv.DictReader(stream)}
            self.assertEqual(medians, {"pace": 10, "h2o": 12})
            self.assertIn("timeout", (raw / "initial/h3/trials.jsonl").read_text())
            self.assertEqual((raw / "h3/example/command").read_text(), "$RUN/body\n")
            self.assertTrue((raw / "h3/manifest-example.json").exists())


if __name__ == "__main__":
    unittest.main()
