"""Bidirectional DataChannels with loopback WebSocket signaling. Optional SSH-forwarded peer."""
import argparse
import hashlib
import ipaddress
import json
import os
import re
import select
import shlex
import socket
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path, PurePosixPath


def ipv4(value):
    ip = ipaddress.IPv4Address(value)
    if ip.packed[0] == 0 or ip.packed[0] >= 224:
        raise ValueError("expected a unicast IPv4 address")
    return ip


def stun_address(value):
    ip, sep, port = value.partition(":")
    if not sep or not port.isascii() or not port.isdigit() or not 1 <= int(port) <= 65535:
        raise ValueError("expected a numeric IPv4 address and port")
    return ipv4(ip), int(port)


def parse_options(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", help="Local binary or absolute POSIX path to the peer binary on the SSH host")
    parser.add_argument("--address", required=True, type=ipv4,
                        help="Browser's permitted IPv4 address as seen by PACE, public address if using STUN")
    parser.add_argument("--browser", choices=("chromium", "firefox"), action="append")
    parser.add_argument("--require-mdns", action="store_true", help="Require a multicast answer in at least one run")
    parser.add_argument("--profiles", action="store_true", help="Check unordered and partial delivery from both peers")
    parser.add_argument("--report", type=Path, help="Write a JSON report without addresses, credentials or file data")
    parser.add_argument("--repeat", type=int, default=1, help="Repeat each offer direction with fresh connections")
    parser.add_argument("--peer-host", help="Explicit SSH alias for a trusted peer, with a preverified host key")
    parser.add_argument("--peer-bind", type=ipv4, help="Local IPv4 interface on the SSH peer")
    parser.add_argument("--ssh-config", type=Path, help="Optional SSH configuration for the trusted host")
    parser.add_argument("--stun", type=stun_address, help="Explicit STUN IPv4:port for both peers in a cross-NAT test")
    args = parser.parse_args(argv)
    # Interpret the remote shell's path before the local OS can rewrite its separators.
    args.binary = PurePosixPath(args.binary) if args.peer_host is not None else Path(args.binary)
    lab = bool(os.getenv("PACE_WEBRTC_LAB_FD"))
    if not 1 <= args.repeat <= 100:
        parser.error("use --repeat 1 to 100")
    if lab:
        paths = 2 if os.getenv("PACE_WEBRTC_AUTOMATIC") or os.getenv("PACE_WEBRTC_RESTART") else 1
        needed = args.repeat * len(args.browser or ("chromium", "firefox")) * 2 * paths
        sockets = os.environ["PACE_WEBRTC_LAB_FD"].split()
        if (len(sockets) != needed or any(not re.fullmatch(r"[0-9]{1,10}", n) for n in sockets)
                or len(set(map(int, sockets))) != needed):
            parser.error(f"expected {needed} distinct inherited sockets for the requested trials")
    if args.report and args.report.exists() and not args.report.is_file():
        parser.error("--report requires a file path")
    if args.peer_host is not None:
        if lab or not args.peer_bind or not args.binary.is_absolute():
            parser.error("--peer-host needs --peer-bind and an absolute binary path, without inherited sockets")
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", args.peer_host):
            parser.error("specify an SSH host alias")
    elif args.peer_bind or args.ssh_config or args.stun:
        parser.error("--peer-bind, --ssh-config and --stun require --peer-host")
    if args.require_mdns and (lab or args.stun):
        parser.error("mDNS is only used for host candidates")
    return args


def command(args, port, env):
    if not args.peer_host:
        return [str(args.binary.resolve()), str(args.address), str(port)]
    # A fixed port on both loopbacks preserves the WebSocket Host check.
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        forward = sock.getsockname()[1]
    remote = ["env"]
    for flag in ("PACE_IO_BACKEND", "PACE_WEBRTC_PROFILES", "PACE_WEBRTC_RESTART"):
        if env.get(flag):
            remote.append(f"{flag}={env[flag]}")
    remote += [str(args.binary), str(args.peer_bind), str(port), str(args.address), str(forward)]
    if args.stun:
        remote += list(map(str, args.stun))
    config = ["-F", str(args.ssh_config)] if args.ssh_config else []
    # A shared SSH master would retain the forwarded port after the test exits.
    return ["ssh", "-T", "-S", "none", "-o", "ControlMaster=no", *config, "-o", "StrictHostKeyChecking=yes", "-o", "BatchMode=yes",
            "-o", "ExitOnForwardFailure=yes", "-o", "ConnectTimeout=8",
            "-L", f"127.0.0.1:{forward}:127.0.0.1:{forward}", args.peer_host, shlex.join(remote)]


def summarize(row, progress, timings):
    # Only explicit protocol fields go into the report. The URL includes a
    # single-use secret and exceptions may include the URL or SDP.
    pair = re.search(r"^(\w+) selected (host|prflx|srflx|relay)/(host|prflx|srflx|relay) mdns=(\d+)/(\d+)",
                     progress, re.MULTILINE)
    if pair:
        row.update(backend=pair[1], local=pair[2], remote=pair[3], mdns=int(pair[4]), mdns_lookups=int(pair[5]))
    restart = re.search(r"^ICE restarted (host|prflx|srflx|relay)/(host|prflx|srflx|relay) mdns=(\d+)/(\d+)",
                        progress, re.MULTILINE)
    if restart:
        row.update(restart=restart[1], restart_remote=restart[2], restart_mdns=int(restart[3]),
                   restart_lookups=int(restart[4]))
    retransmissions = re.search(r"retransmissions=(\d+)", progress)
    if retransmissions:
        row["retransmissions"] = int(retransmissions[1])
    stages = ("websocket", "signaled", "ice", "dtls", "dcep", "restart", "restarted", "offline", "transfer")
    row["elapsed_ms"] = {k: timings[k] for k in stages if isinstance(timings.get(k), (int, float))}
    if row.get("ok"):
        row["phase"] = "complete"
    elif "restart" in timings and "restarted" not in timings:
        # The signaling socket also closes on failure, even if the replacement
        # was never nominated and transfer on the new path never began.
        row["phase"] = "restart"
    elif "transfer" in timings:
        row["phase"] = "verification"
    elif "offline" in timings:
        row["phase"] = "transfer"
    elif "restarted" in timings:
        row["phase"] = "signaling-close"
    elif "dcep" in timings:
        row["phase"] = "delivery" if row.get("profiles") else "signaling-close"
    elif "dtls" in timings:
        row["phase"] = "sctp-dcep"
    elif pair:
        row["phase"] = "dtls"
    elif "ice" in timings or "signaled" in timings:
        # The browser can connect before PACE accepts the selected address.
        row["phase"] = "ice"
    elif "websocket" in timings:
        row["phase"] = "sdp"


def safe_message(message):
    return re.sub(r"/ice/[a-f0-9]{32}", "/ice/[redacted]", str(message))



class Page(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/":
            self.send_error(404)
            return
        body = (Path(__file__).resolve().parents[2] / "examples/webrtc/index.html").read_bytes()
        if self.server.stun:
            host, port = self.server.stun
            setting = "iceServers: " + json.dumps([{"urls": f"stun:{host}:{port}"}])
            body = body.replace(b"iceServers: []", setting.encode("ascii"))
        if os.getenv("PACE_WEBRTC_PERMISSION_CYCLE"):
            body = body.replace(b", 30000);", b", 345000);")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def run(args, port, browser, row, lab_fd=None, next_fd=None):
    mode = row["offer"]
    page = browser.new_page()
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    env = os.environ.copy()
    if args.profiles:
        env["PACE_WEBRTC_PROFILES"] = "1"
    if lab_fd is not None:
        env["PACE_WEBRTC_LAB_FD"] = str(lab_fd)
    if next_fd is not None:
        key = "PACE_WEBRTC_BACKUP_FD" if env.get("PACE_WEBRTC_AUTOMATIC") else "PACE_WEBRTC_NEXT_FD"
        env[key] = str(next_fd)
    result = ""
    timings = {}
    peer = None
    consumed_url = False
    try:
        peer = subprocess.Popen(command(args, port, env), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, env=env,
                                pass_fds=tuple(fd for fd in (lab_fd, next_fd) if fd is not None))
        if not select.select([peer.stdout], [], [], 15 if args.peer_host else 5)[0]:
            raise RuntimeError("signaling listener did not start")
        url = peer.stdout.readline().strip()
        consumed_url = True
        origin = re.escape(f"http://127.0.0.1:{port}/#127.0.0.1:")
        if not re.fullmatch(origin + r"\d+/ice/[a-f0-9]{32}", url):
            raise RuntimeError("unexpected signaling URL")
        row["phase"] = "signaling"
        page.goto(url)
        sample = os.urandom(49153)
        page.locator("#file").set_input_files({
            "name": "check.bin", "mimeType": "application/octet-stream", "buffer": sample
        })
        start = time.monotonic()
        page.locator("#" + mode).click()
        timeout = 350 if env.get("PACE_WEBRTC_PERMISSION_CYCLE") else 35
        while not page.locator("body").get_attribute("data-result"):
            if peer.poll() not in (None, 0) or time.monotonic() - start > timeout:
                break
            page.wait_for_timeout(40)
        elapsed = time.monotonic() - start
        timings = json.loads(page.locator("body").get_attribute("data-timings") or "{}")
        log = page.locator("#events").inner_text()
        if page.locator("body").get_attribute("data-result") != "passed" or errors:
            raise RuntimeError(f"{mode} peer={peer.poll()} {errors} {log}")
        if not re.search(r"Browser ICE (connected|completed)", log):
            raise RuntimeError("browser never confirmed ICE")
        if peer.wait(timeout=5):
            raise RuntimeError("PACE peer failed")
        result = peer.stdout.read()
        if lab_fd is not None or args.stun:
            expected = "relay" if os.getenv("PACE_WEBRTC_LAB_RELAY") else "srflx"
            if f"selected {expected}/" not in result:
                raise RuntimeError(f"wrong path {result}")
        if os.getenv("PACE_WEBRTC_RESTART") and ("ICE restarted" not in result or
                                                 not {"restart", "restarted"} <= timings.keys()):
            raise RuntimeError("missing ICE restart")
        if mode == "browser-offer" and env.get("PACE_WEBRTC_PERMISSION_CYCLE") and (
                elapsed < 305 or "TURN permission cycle completed" not in result):
            raise RuntimeError("missing post-renewal transfer")
        if next_fd is not None and not env.get("PACE_WEBRTC_AUTOMATIC") and "ICE restarted relay" not in result:
            raise RuntimeError("restart did not switch to TURN")
        role = "active" if mode == "browser-offer" else "passive"
        if "Browser DTLS connected" not in log or "selected " not in result or (
            f"DTLS verified role={role}" not in result
        ):
            raise RuntimeError("missing nomination or mutual DTLS")
        if env.get("PACE_WEBRTC_PROFILES"):
            for index in range(5):
                if f"profile {index} verified" not in result or any(
                        f"Delivery verified {side}-{index}" not in log for side in ("pace", "browser")):
                    raise RuntimeError(f"missing delivery profile {index}")
        for label in ("pace", "browser"):
            if not re.search(rf"Verified {label} id=\d+ binary=65536", log) or not re.search(
                rf"verified {label} id=\d+ binary=65536", result
            ):
                raise RuntimeError(f"missing transfer on {label}")
        if ("Signaling closed" not in log or "Bidirectional DataChannel passed" not in log
                or "DataChannel passed reopened=" not in result):
            raise RuntimeError("missing signaling shutdown or reopened channel")
        digest = f"file bytes={len(sample)} sha256={hashlib.sha256(sample).hexdigest()}"
        if digest not in log or digest not in result:
            raise RuntimeError("browser, PACE and driver did not agree on file length and digest")
        requested = os.getenv("PACE_IO_BACKEND", "automatic")
        if requested != "automatic" and not result.startswith(requested + " selected "):
            raise RuntimeError(f"backend mismatch: {requested}, {result}")
        if not {"websocket", "signaled", "ice", "dtls", "dcep", "offline", "transfer"} <= timings.keys():
            raise RuntimeError("missing browser phase timing")
        row["ok"] = True
        print(mode, f"{elapsed:.2f}s", result.strip().replace("\n", " "), flush=True)
        return bool(re.search(r"mdns=[1-9]", result))
    finally:
        if peer is not None:
            if peer.poll() is None:
                peer.kill()
            progress, diagnostics = peer.communicate()
            if consumed_url and progress:
                print(safe_message(progress.strip()), flush=True)
                result += progress
            if diagnostics:
                print(safe_message(diagnostics.strip()), flush=True)
        summarize(row, result, timings)
        page.close()


def main():
    args = parse_options()
    from playwright.sync_api import sync_playwright

    lab = bool(os.getenv("PACE_WEBRTC_LAB_FD"))
    sockets = iter(map(int, os.getenv("PACE_WEBRTC_LAB_FD", "").split()))
    resolved = False
    failures = []
    rows = []
    with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server, sync_playwright() as pw:
        server.stun = ("192.0.2.1", 3478) if lab else args.stun
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            for name in args.browser or ("chromium", "firefox"):
                flags = []
                if name == "chromium" and lab:
                    flags = ["--disable-features=WebRtcHideLocalIpsWithMdns", "--no-proxy-server"]
                browser = getattr(pw, name).launch(headless=True, args=flags)
                print(name, browser.version, flush=True)
                try:
                    for index in range(1, args.repeat + 1):
                        for mode in ("browser-offer", "pace-offer"):
                            row = dict(browser=name, version=browser.version, offer=mode, trial=index, ok=False,
                                       phase="listener", profiles=args.profiles or bool(os.getenv("PACE_WEBRTC_PROFILES")))
                            rows.append(row)
                            try:
                                migrate = lab and (os.getenv("PACE_WEBRTC_AUTOMATIC") or os.getenv("PACE_WEBRTC_RESTART"))
                                resolved |= run(args, server.server_port, browser, row, next(sockets) if lab else None,
                                                next(sockets) if migrate else None)
                            except Exception as exc:
                                failures.append(f"{name} {mode} {row['phase']}: {safe_message(exc)}")
                            if args.report:
                                args.report.write_text(json.dumps({"schema": 1, "attempts": rows}, indent=2) + "\n",
                                                       encoding="utf-8")
                finally:
                    browser.close()
        finally:
            server.shutdown()
            worker.join()
    if failures:
        raise RuntimeError("\n".join(failures))
    if args.require_mdns and not resolved:
        raise RuntimeError("no host name was resolved via multicast")


if __name__ == "__main__":
    main()
