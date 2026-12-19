"""Local browser bidirectional DataChannel test. No external signaling or STUN."""
import argparse
import hashlib
import ipaddress
import os
import re
import select
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from playwright.sync_api import sync_playwright


class Page(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/":
            self.send_error(404)
            return
        body = (Path(__file__).resolve().parents[2] / "examples/webrtc/index.html").read_bytes()
        if os.getenv("PACE_WEBRTC_LAB_FD"):
            body = body.replace(b"iceServers: []", b"iceServers: [{urls: 'stun:192.0.2.1:3478'}]")
        if os.getenv("PACE_WEBRTC_PERMISSION_CYCLE"):
            body = body.replace(b", 30000);", b", 345000);")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def run(binary, address, port, browser, mode, lab_fd=None, next_fd=None):
    page = browser.new_page()
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    env = os.environ.copy()
    if lab_fd is not None:
        env["PACE_WEBRTC_LAB_FD"] = str(lab_fd)
    if next_fd is not None:
        key = "PACE_WEBRTC_BACKUP_FD" if env.get("PACE_WEBRTC_AUTOMATIC") else "PACE_WEBRTC_NEXT_FD"
        env[key] = str(next_fd)
    peer = subprocess.Popen([binary, address, str(port)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            env=env, pass_fds=tuple(fd for fd in (lab_fd, next_fd) if fd is not None))
    try:
        if not select.select([peer.stdout], [], [], 5)[0]:
            raise RuntimeError("signaling listener did not start")
        url = peer.stdout.readline().strip()
        if not url.startswith(f"http://127.0.0.1:{port}/#127.0.0.1:"):
            raise RuntimeError("unexpected signaling URL")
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
        log = page.locator("#events").inner_text()
        if page.locator("body").get_attribute("data-result") != "passed" or errors:
            raise RuntimeError(f"{mode} peer={peer.poll()} {errors} {log}")
        if not re.search(r"Browser ICE (connected|completed)", log):
            raise RuntimeError("browser never confirmed ICE")
        if peer.wait(timeout=5):
            raise RuntimeError("PACE peer failed")
        result = peer.stdout.read()
        if lab_fd is not None:
            expected = "relay" if os.getenv("PACE_WEBRTC_LAB_RELAY") else "srflx"
            if f"selected {expected}/" not in result:
                raise RuntimeError(f"wrong path {result}")
        if mode == "browser-offer" and os.getenv("PACE_WEBRTC_RESTART") and "ICE restarted" not in result:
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
        print(mode, f"{elapsed:.2f}s", result.strip().replace("\n", " "), flush=True)
        return bool(re.search(r"mdns=[1-9]", result))
    finally:
        if peer.poll() is None:
            peer.kill()
        peer.wait()
        # The first stdout line is the single-use URL. Never include it in a failure report.
        if "url" in locals():
            progress = peer.stdout.read()
            if progress:
                print(progress.strip(), flush=True)
        diagnostics = peer.stderr.read()
        if diagnostics:
            print(diagnostics.strip(), flush=True)
        page.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--address", required=True, type=ipaddress.IPv4Address,
                        help="Local interface shared by the browser and PACE")
    parser.add_argument("--browser", choices=("chromium", "firefox"), action="append")
    parser.add_argument("--require-mdns", action="store_true", help="Require a real mDNS answer in at least one run")
    parser.add_argument("--profiles", action="store_true", help="Also check unordered and partial delivery from both peers")
    args = parser.parse_args()
    if args.profiles:
        os.environ["PACE_WEBRTC_PROFILES"] = "1"
    sockets = iter(map(int, os.getenv("PACE_WEBRTC_LAB_FD", "").split()))
    resolved = False
    failures = []
    with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server, sync_playwright() as pw:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            for name in args.browser or ("chromium", "firefox"):
                flags = []
                if name == "chromium" and os.getenv("PACE_WEBRTC_LAB_FD"):
                    flags = ["--disable-features=WebRtcHideLocalIpsWithMdns", "--no-proxy-server"]
                browser = getattr(pw, name).launch(headless=True, args=flags)
                print(name, browser.version, flush=True)
                try:
                    for mode in ("browser-offer", "pace-offer"):
                        try:
                            lab = os.getenv("PACE_WEBRTC_LAB_FD")
                            migrate = lab and (os.getenv("PACE_WEBRTC_AUTOMATIC") or
                                               (mode == "browser-offer" and os.getenv("PACE_WEBRTC_RESTART")))
                            resolved |= run(args.binary.resolve(), str(args.address), server.server_port, browser, mode,
                                            next(sockets) if lab else None, next(sockets) if migrate else None)
                        except Exception as exc:
                            failures.append(f"{name} {mode} {exc}")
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
