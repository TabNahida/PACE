import csv
import gzip
import io
import json
from pathlib import Path
import tempfile
import unittest

import summarize


class SummaryTest(unittest.TestCase):
    def test_stack_decoding_and_stage_attribution(self):
        data = (
            "   100 cycles:\n"
            "\tffffffff82e1fa55 udp_sendmsg ([kernel.kallsyms])\n"
            "\tffffffff82cc469a __sys_sendto ([kernel.kallsyms])\n\n"
            "   200 cycles:\n"
            "\t556e540ec700 _aesni_ctr32_6x (pace_external_peer)\n"
            "\t556e53fe07b6 pace::quic::wire::protection::open(...) (pace_external_peer)\n\n"
            "   300 cycles:\n"
            "\t7f7ef341d720 cfree (libc.so.6)\n"
            "\t556e53fe0116 packet_space::remember(...) (pace_external_peer)\n\n"
            "   400 cycles:\n"
            "\t7f7ef341d720 [unknown] (libc.so.6)\n"
            "\t556e53fe0116 pace::io_context::run_loop() (pace_external_peer)\n"
        )
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "sample.stacks.gz"
            path.write_bytes(gzip.compress(data.encode()))
            result = [(period, summarize.identify(symbols, kernel))
                      for period, symbols, kernel in summarize.stacks(path)]
        self.assertEqual(result, [
            (100, "UDP send (kernel)"), (200, "Packet protection (receive)"),
            (300, "Allocation"), (400, "Other userspace"),
        ])

    def test_pairs_use_trial_numbers_after_rotation(self):
        outcomes = (
            ("parent", 1, 100), ("native", 1, 105),
            ("native", 2, 111), ("parent", 2, 100),
            ("native", 3, 98), ("parent", 3, 100),
        )
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            ledger = directory / "trials.jsonl"
            ledger.write_text("".join(
                json.dumps({"peer": peer, "trial": trial, "requests_per_s": rate}) + "\n"
                for peer, trial, rate in outcomes
            ))
            output = io.StringIO()
            summarize.pairs(directory, csv.writer(output))
            self.assertEqual(output.getvalue().splitlines()[1], "native,3,1.05,0.98,1.11,2")
            ledger.write_text(ledger.read_text() + '{"peer":"native","trial":4,"requests_per_s":100}\n')
            with self.assertRaisesRegex(ValueError, "incomplete native pairs"):
                summarize.pairs(directory, csv.writer(output))


if __name__ == "__main__":
    unittest.main()
