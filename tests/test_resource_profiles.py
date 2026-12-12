"""Check the units and validation of the resource-profile comparison."""

import importlib.util
import json
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch


script = Path(__file__).resolve().parents[1] / "scripts" / "compare_resource_profiles.py"
spec = importlib.util.spec_from_file_location("compare_resource_profiles", script)
profiles = importlib.util.module_from_spec(spec)
spec.loader.exec_module(profiles)


class ResourceProfiles(unittest.TestCase):
    def probe(self, name, **fields):
        data = dict(profile="low-cpu", backend="kqueue", **fields)
        result = subprocess.CompletedProcess([], 0, stdout=json.dumps(data))
        with patch.object(profiles.subprocess, "run", return_value=result):
            return profiles.run_probe("probe", name, "low-cpu")

    def test_cpu_and_instructions_per_query(self):
        row = self.probe("dns_cpu", queries=4, batches=5, queries_per_second=2, p50_ns=2, p99_ns=4, resident_bytes=1024, cpu_ns=100, instructions=2000)
        self.assertEqual(row["cpu_ns_per_op"], 5)
        self.assertEqual(row["instructions_per_op"], 100)
        self.assertEqual(profiles.cpu_delta(row, {"throughput": {"cpu_ns_per_op": 10}}), -50)
        self.assertIsNone(profiles.cpu_delta(row, {}))

    def test_distinct_udp_phases(self):
        row = self.probe("udp", packets=2, payload_bytes=8, immediate_packets=4, immediate_cpu_ns=40,
                         cpu_ns=6, verified=True, packets_per_second=2, retained_capacity_bytes=16,
                         peak_rss_bytes=8192, p50_ns=3, p99_ns=7)
        self.assertEqual(row["immediate_cpu_ns_per_packet"], 10)
        self.assertEqual(row["cpu_ns_per_op"], 3)
        self.assertIsNone(row["instructions_per_op"])

    def test_bulk_uses_bytes_in_both_directions(self):
        row = self.probe("h2", connections=1, requests=8, window=1, resident_bytes=128,
                         resident_after_bulk_bytes=256, requests_per_second=2, p50_ns=3, p99_ns=4,
                         bulk_bytes_per_second=7, verified=True, cpu_ns=800, bulk_cpu_ns=5,
                         bulk_payload_bytes=2**19)
        self.assertEqual(row["bulk_cpu_ns_per_mib"], 10)
        self.assertEqual(row["cpu_ns_per_op"], 100)

    def test_invalid_or_unresolved_clock(self):
        fields = dict(burst_requests=1, burst_requests_per_second=2, p50_ns=3, p99_ns=4, resident_bytes=1024)
        for counter in (-1, True, None, "123"):
            with self.assertRaises(ValueError):
                self.probe("http1", **fields, cpu_ns=counter)
        row = self.probe("http1", **fields, cpu_ns=0)
        self.assertIsNone(row["cpu_ns_per_op"])
        self.assertIsNone(profiles.cpu_delta(row, {"throughput": {"cpu_ns_per_op": 5}}))

    def test_parked_socket_data_must_be_verified(self):
        with self.assertRaisesRegex(ValueError, "verification"):
            self.probe("udp_parked", verified=False, sockets=128, payload_bytes=64)
