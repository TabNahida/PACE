"""Offline checks for the browser driver's field-test boundaries and failure reports."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path, PurePosixPath, PureWindowsPath
import shlex
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "webrtc_browser", Path(__file__).with_name("interop") / "webrtc_browser.py"
)
BROWSER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BROWSER)


@mock.patch.dict(os.environ, {}, clear=True)
class BrowserDriver(unittest.TestCase):
    local = ["/opt/pace examples/webrtc_signaling", "--address", "10.1.1.2"]
    remote = ["--peer-host", "pace-test", "--peer-bind", "10.1.1.3"]

    def test_local_does_not_forward_or_configure_stun(self):
        args = BROWSER.parse_options(self.local)
        self.assertEqual(BROWSER.command(args, 8000, {}), [str(args.binary.resolve()), "10.1.1.2", "8000"])
        self.assertIsNone(args.stun)

    def test_field_checks_are_explicit(self):
        for extra in (["--stun", "192.0.2.1:3478"], ["--ssh-config", "config"], ["--peer-host", "host"],
                      [*self.remote, "--peer-host=-unexpected"], [*self.remote, "--peer-bind", "host.invalid"],
                      [*self.remote, "--stun", "224.0.0.1:3478"], [*self.remote, "--stun", "192.0.2.1:0"],
                      [*self.remote, "--stun", "192.0.2.1:65536"], ["--repeat", "0"], ["--repeat", "101"]):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                BROWSER.parse_options(self.local + extra)
        with mock.patch.dict(os.environ, {"PACE_WEBRTC_LAB_FD": "7"}):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                BROWSER.parse_options(self.local + self.remote)

    def test_lab_requires_fresh_sockets_for_each_direction_browser_trial_and_path(self):
        for layout, count in [({}, 12), ({"PACE_WEBRTC_AUTOMATIC": "1"}, 24), ({"PACE_WEBRTC_RESTART": "1"}, 24)]:
            fds = list(map(str, range(7, 7 + count)))
            with self.subTest(layout=layout), mock.patch.dict(os.environ, layout):
                args = self.local + ["--repeat", "3"]
                os.environ["PACE_WEBRTC_LAB_FD"] = " ".join(fds)
                self.assertEqual(BROWSER.parse_options(args).repeat, 3)
                for bad in [fds[1:], fds + ["99"], [*fds[:-1], "07"], [*fds[:-1], "invalid"]]:
                    os.environ["PACE_WEBRTC_LAB_FD"] = " ".join(bad)
                    with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                        BROWSER.parse_options(args)
        with mock.patch.dict(os.environ, {"PACE_WEBRTC_LAB_FD": "7 8"}):
            BROWSER.parse_options(self.local + ["--browser", "chromium"])

    def test_remote_binary_uses_posix_paths_even_on_windows(self):
        with mock.patch.object(BROWSER, "Path", PureWindowsPath):
            local = BROWSER.parse_options(self.local)
            self.assertIsInstance(local.binary, PureWindowsPath)
            remote = BROWSER.parse_options(self.local + self.remote)
            self.assertIsInstance(remote.binary, PurePosixPath)
            self.assertEqual(str(remote.binary), self.local[0])
            for invalid in ("relative/peer", r"C:\tools\peer.exe"):
                with self.subTest(path=invalid), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    BROWSER.parse_options([invalid, *self.local[1:], *self.remote])

    def test_ssh_uses_loopback_and_only_forwards_selected_settings(self):
        args = BROWSER.parse_options(self.local + self.remote + ["--stun", "192.0.2.1:3478"])
        with mock.patch.object(BROWSER.socket, "socket") as sock:
            sock.return_value.__enter__.return_value.getsockname.return_value = ("127.0.0.1", 15321)
            command = BROWSER.command(args, 8000, {"PACE_WEBRTC_PROFILES": "1", "UNRELATED": "secret"})
        self.assertIn("StrictHostKeyChecking=yes", command)
        self.assertIn("127.0.0.1:15321:127.0.0.1:15321", command)
        self.assertIn("ExitOnForwardFailure=yes", command)
        self.assertEqual(command[-2], "pace-test")
        self.assertEqual(shlex.split(command[-1]), ["env", "PACE_WEBRTC_PROFILES=1", self.local[0], "10.1.1.3",
                                                   "8000", "10.1.1.2", "15321", "192.0.2.1", "3478"])

    def test_reports_exclude_addresses_and_tokens(self):
        row = {"ok": False}
        token = "c1" * 16
        log = ("http://127.0.0.1:8000/#127.0.0.1:8888/ice/" + token +
               "\nio_uring selected srflx/prflx mdns=0/0\nICE restarted relay/srflx mdns=1/2\nretransmissions=3\n")
        BROWSER.summarize(row, log, {"ice": 150.0, "restart": 300.0, "address": 1234})
        self.assertEqual(row["phase"], "restart")
        self.assertEqual((row["local"], row["remote"], row["restart"]), ("srflx", "prflx", "relay"))
        self.assertEqual((row["restart_remote"], row["restart_mdns"], row["restart_lookups"]), ("srflx", 1, 2))
        self.assertEqual(row["retransmissions"], 3)
        self.assertNotIn("127.0.0.1", json.dumps(row))
        self.assertNotIn("address", json.dumps(row))
        self.assertNotIn(token, json.dumps(row))
        self.assertNotIn(token, BROWSER.safe_message(log))

    def test_reports_distinguish_setup_and_data_failure(self):
        for mark, phase in [("websocket", "sdp"), ("signaled", "ice"), ("ice", "ice"), ("dtls", "sctp-dcep"),
                            ("dcep", "delivery"), ("restarted", "signaling-close"), ("offline", "transfer"),
                            ("transfer", "verification")]:
            with self.subTest(mark=mark):
                row = {"profiles": True}
                BROWSER.summarize(row, "", {mark: 101})
                self.assertEqual(row["phase"], phase)
        row = {"ok": False}
        BROWSER.summarize(row, "kqueue selected host/host mdns=1/2", {"ice": 101})
        self.assertEqual(row["phase"], "dtls")
        row = {"ok": False, "profiles": False}
        BROWSER.summarize(row, "", {"dcep": 10, "restart": 15, "offline": 19015})
        self.assertEqual(row["phase"], "restart")
        row = {"ok": True}
        BROWSER.summarize(row, "kqueue selected host/host mdns=1/2", {"transfer": 430})
        self.assertEqual(row["phase"], "complete")
        self.assertEqual(row["mdns"], 1)
