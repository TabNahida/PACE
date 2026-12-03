from pathlib import Path
import tempfile
import unittest

from prepare_msquic import prepare, replace_once


class PrepareMsQuic(unittest.TestCase):
    def test_replacement_requires_a_single_match(self):
        self.assertEqual(replace_once("keep old", "old", "new"), "keep new")
        for text in ("", "old old"):
            with self.subTest(text=text):
                with self.assertRaisesRegex(ValueError, "unexpected SecNetPerf source"):
                    replace_once(text, "old", "new")

    def test_unexpected_source_keeps_existing_files_intact(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory, "src", "perf", "lib")
            base.mkdir(parents=True)
            header = base / "SecNetPerf.h"
            header.write_text("0x8000000\n")
            (base / "PerfClient.h").write_text("unexpected\n")
            with self.assertRaisesRegex(ValueError, "unexpected SecNetPerf source"):
                prepare(Path(directory))
            self.assertEqual(header.read_text(), "0x8000000\n")


if __name__ == "__main__":
    unittest.main()
