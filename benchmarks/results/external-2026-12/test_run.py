import base64
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import unittest


spec = importlib.util.spec_from_file_location("external_run", Path(__file__).with_name("run.py"))
run = importlib.util.module_from_spec(spec)
spec.loader.exec_module(run)


class ExternalBenchmarks(unittest.TestCase):
    def test_rotation_covers_each_order(self):
        peers = ("pace", "nginx", "h2o")
        orders = {tuple(run.rotation(peers, trial)) for trial in range(6)}
        self.assertEqual(len(orders), 6)
        self.assertTrue(all(set(order) == set(peers) for order in orders))

    def test_cpu_list_expands_ranges(self):
        self.assertEqual(run.cpu_list("2,4-7,10"), {2, 4, 5, 6, 7, 10})

    def test_histogram_count_and_nearest_rank(self):
        self.assertEqual(
            run.values({100: 1, 4: 94, 20: 4, 3: 1}),
            {"requests": 100, "p50_us": 4, "p95_us": 4, "p99_us": 20},
        )
        with self.assertRaisesRegex(ValueError, "empty"):
            run.values({})

    def test_wrk_count_latency_and_errors(self):
        output = "counts 700 2000000 0 0 0 0 0\nlatency_us 4.5 5.0 7.0\n"
        self.assertEqual(run.parse_wrk(output)["requests_per_s"], 350)
        self.assertEqual(run.parse_wrk(output)["p99_us"], 7)
        with self.assertRaisesRegex(ValueError, "bad wrk counters"):
            run.parse_wrk(output.replace("0 0\n", "0 1\n"))

    def test_h2load_requires_matching_log_and_valid_http(self):
        report = (
            "Application protocol: h2c\nfinished in 1.00s, 2.0 req/s\n"
            "requests: 2 total, 2 started, 2 done, 2 succeeded, 0 failed, 0 errored, 0 timeout\n"
        )
        with tempfile.TemporaryDirectory() as path:
            log = Path(path, "log")
            log.write_text("1700000000\t200\t2\n1700000010\t200\t6\n")
            result, histogram = run.parse_h2load(report, log)
            self.assertEqual(result["p95_us"], 6)
            self.assertEqual(histogram, {2: 1, 6: 1})
            with self.assertRaisesRegex(ValueError, "HTTP/2"):
                run.parse_h2load(report.replace("h2c", "http/1.1"), log)
            log.write_text("1700000000\t200\t2\n")
            with self.assertRaisesRegex(ValueError, "differs"):
                run.parse_h2load(report, log)
            log.write_text("1700000000\t404\t2\n")
            with self.assertRaisesRegex(ValueError, "status 404"):
                run.parse_h2load(report, log)

    def test_close_medians_or_overlapping_ranges_trigger_extra_rounds(self):
        def rows(a, b):
            return [{"peer": peer, "rate": rate} for peer, rates in (("pace", a), ("peer", b)) for rate in rates]

        self.assertTrue(run.close_results(rows([100, 101], [103, 104]), "rate"))
        self.assertTrue(run.close_results(rows([99, 100, 200], [150, 160, 170]), "rate"))
        self.assertFalse(run.close_results(rows([99, 100], [150, 160]), "rate"))

    def test_summary_counts_valid_trials_with_full_range(self):
        rows = [{"peer": "pace", "case": ["h3"], "requests_per_s": rate} for rate in (5, 8, 3)]
        rows += [{"peer": "pace", "case": ["h3"], "error": "failed"}]
        self.assertEqual(
            list(run.summarize(rows)),
            [{"case": ("h3",), "peer": "pace", "trials": 3, "requests_per_s": [5, 3, 8]}],
        )

    def test_quic_requires_full_bulk_transfer_and_latency_output(self):
        bulk = "Result: Download 67108864 bytes @ 1048576 kbps (500.000 ms)."
        self.assertEqual(run.parse_quic(bulk, ("bulk",))["mib_per_s"], 128)
        with self.assertRaisesRegex(ValueError, "incomplete"):
            run.parse_quic(bulk.replace("67108864", "67108863"), ("bulk",))
        latency = "Result: 11410 RPS, Latency,us 0th: 81, 50th: 85, 90th: 92, 99th: 112, 99.9th: 230"
        self.assertEqual(run.parse_quic(latency, ("latency",))["p99_us"], 112)
        with self.assertRaisesRegex(ValueError, "missing"):
            run.parse_quic("App Main returning status 0", ("latency",))

    def test_ngtcp2_h3_serves_the_shared_fixtures(self):
        scratch = Path("fixtures")
        cert, key = scratch / "cert.pem", scratch / "key.pem"
        command, config = run.http_config("ngtcp2", "h3", 1, 38443, scratch, cert, key)
        self.assertIsNone(config)
        self.assertEqual(command, [
            run.NGTCP2_H3, "--quiet", "--ciphers", run.CIPHER, "--groups", "X25519",
            "--htdocs", scratch / "www", "127.0.0.1", 38443, key, cert,
        ])

    def test_ngtcp2_transport_uses_the_common_initial_windows(self):
        cert, key = Path("cert.pem"), Path("key.pem")
        command = run.quic_config("ngtcp2", 38443, "4", cert, key)
        self.assertEqual(command, [
            run.NGTCP2_PERF, "--quiet", "--ciphers", run.CIPHER, "--groups", "X25519",
            "--cc=cubic", "--max-data=4194304", "--max-stream-data-bidi-local=262144",
            "--max-stream-data-bidi-remote=262144", "--max-stream-data-uni=262144",
            "127.0.0.1", 38443, key, cert,
        ])

    def test_quiche_transport_uses_secnetperf_and_the_common_initial_windows(self):
        cert, key = Path("cert.pem"), Path("key.pem")
        self.assertEqual(run.quic_config("quiche", 38443, "4", cert, key), [
            run.QUICHE_SERVER, "--listen", "127.0.0.1:38443", "--cert", cert, "--key", key,
            "--no-retry", "--http-version", "perf", "--cc-algorithm=cubic",
            "--max-data=4194304", "--max-stream-data=262144",
        ])

    def test_quiche_h3_serves_the_shared_fixtures(self):
        scratch = Path("fixtures")
        cert, key = scratch / "cert.pem", scratch / "key.pem"
        command, config = run.http_config("quiche", "h3", 1, 38443, scratch, cert, key)
        self.assertIsNone(config)
        self.assertEqual(command, [
            run.QUICHE_SERVER, "--listen", "127.0.0.1:38443", "--cert", cert, "--key", key,
            "--no-retry", "--http-version", "HTTP/3", "--root", scratch / "www",
        ])

    def test_summary_csv_matches_trial_extrema(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            samples = [{"case": ["h1", 1, 64], "peer": "pace", "p99_us": value} for value in (12, 34, 56)]
            run.save_summary(output, samples)
            self.assertIn("h1-1-64,pace,3,p99_us,34,12,56", (output / "summary.csv").read_text())

    def test_echo_requires_all_validated_messages(self):
        output = '{"requests":40000,"seconds":0.5,"p50_us":52,"p99_us":87,"validated":true}'
        self.assertEqual(run.parse_echo(output, 40000), {
            "requests": 40000, "requests_per_s": 80000, "p50_us": 52, "p99_us": 87,
        })
        for invalid in (output.replace("40000", "39999"), output.replace("true", "false"),
                        output.replace("0.5", "NaN"), output.replace("0.5", "true"),
                        output.replace("87", "50"), "[]"):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                run.parse_echo(invalid, 40000)

    def test_echo_cases_share_one_connection_and_size_matrix(self):
        self.assertEqual(run.cases_for("tcp"), [("tcp", 8, 64)])
        self.assertEqual(run.cases_for("ws"), [("ws", 1, 64), ("ws", 8, 64), ("ws", 1, 16384)])

    def test_http_language_peers_receive_matching_workers_and_tls_fixtures(self):
        cert, key = Path("cert"), Path("key")
        for impl, binary in (("go", run.GO), ("hyper", run.RUST)):
            for mode, tls in (("h1", []), ("h1-tls", [cert, key]), ("h2", []), ("h2-tls", [cert, key])):
                self.assertEqual(run.http_config(impl, mode, 4, 1234, Path("."), cert, key),
                                 ([binary, mode, 1234, 4, *tls], None))

    def test_tls_suite_measures_both_pace_crypto_builds(self):
        self.assertEqual(run.TLS_PEERS, ("pace", "pace-aws", "openssl", "rustls"))
        self.assertNotEqual(run.PEER, run.PEER_AWS)
        self.assertEqual(run.PEER.name, run.PEER_AWS.name)
        self.assertEqual({run.rotation(run.TLS_PEERS, trial)[0] for trial in range(4)}, set(run.TLS_PEERS))

    def test_requested_case_matrices(self):
        self.assertEqual(len(run.cases_for("http")), 16)
        self.assertEqual(len(run.cases_for("tls")), 12)
        self.assertEqual(len(run.cases_for("quic")), 2)
        self.assertEqual(len(run.cases_for("h3")), 2)


class EchoClient(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = os.environ.get("CXX", "c++")
        if not shutil.which(compiler):
            raise unittest.SkipTest("wire tests require a C++20 compiler")
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.binary = Path(directory.name) / "echo-client"
        subprocess.run([compiler, "-std=c++20", "-pthread", str(run.HERE / "echo_client.cpp"),
                        "-o", str(cls.binary)], check=True)

    def test_fragmented_binary_echo_and_corrupt_replies(self):
        for fault in (None, "accept", "bytes", "length", "close"):
            with self.subTest(fault=fault), socket.socket() as listener:
                listener.bind(("127.0.0.1", 0))
                listener.listen()
                listener.settimeout(5)
                port = str(listener.getsockname()[1])
                client = subprocess.Popen([self.binary, "ws", port, "1", "64", "0", "1"],
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                try:
                    connection, _ = listener.accept()
                    with connection, connection.makefile("rb") as stream:
                        connection.settimeout(5)
                        self.assertEqual(stream.readline(), b"GET / HTTP/1.1\r\n")
                        headers = {}
                        for line in iter(stream.readline, b"\r\n"):
                            key, value = line.split(b":", 1)
                            headers[key.lower()] = value.strip()
                        nonce = headers[b"sec-websocket-key"]
                        self.assertEqual(len(base64.b64decode(nonce, validate=True)), 16)
                        digest = hashlib.sha1(nonce + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest()
                        accept = b"invalid" if fault == "accept" else base64.b64encode(digest)
                        connection.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: WebSocket\r\n"
                                           b"Connection: upgrade\r\nSec-WebSocket-Accept: " + accept + b"\r\n\r\n")
                        if fault != "accept":
                            self.assertEqual(stream.read(2), bytes((0x82, 0xc0)))
                            mask, encoded = stream.read(4), stream.read(64)
                            payload = bytearray(val ^ mask[i % 4] for i, val in enumerate(encoded))
                            if fault == "bytes":
                                payload[-1] ^= 255
                            elif fault == "length":
                                payload.pop()
                            connection.sendall(bytes((2, 30)) + payload[:30]
                                               + bytes((0x80, len(payload) - 30)) + payload[30:])
                            if fault in (None, "close"):
                                self.assertEqual(stream.read(2), bytes((0x88, 0x82)))
                                mask, status = stream.read(4), stream.read(2)
                                self.assertEqual(bytes(x ^ mask[i] for i, x in enumerate(status)), bytes((3, 232)))
                                if fault is None:
                                    connection.sendall(bytes((0x88, 2, 3, 232)))
                    stdout, stderr = client.communicate(timeout=5)
                    self.assertEqual(client.returncode == 0, fault is None, stderr)
                    if fault is None:
                        self.assertEqual(run.parse_echo(stdout, 1)["requests"], 1)
                finally:
                    client.kill()
                    client.communicate()


if __name__ == "__main__":
    unittest.main()
