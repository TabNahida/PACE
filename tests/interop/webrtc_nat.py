"""Run as sudo in a disposable Linux VM. No external network or public TURN."""
import argparse
import contextlib
from functools import partial
import os
from pathlib import Path
import pwd
import socket
import subprocess
import sys
import tempfile
import time

from p2p_nat import lab


def interrupt(router, sockets):
    # Each offer direction uses a fresh pair of sockets. Break the old
    # mapping only after the replacement starts sending.
    for i in range(0, len(sockets), 2):
        old, new = (sock.getsockname()[1] for sock in sockets[i:i+2])
        subprocess.run(["ip", "netns", "exec", router, "nft", "-f", "-"], text=True, check=True, input=f"""
table ip handover{i} {{
    set switched {{
        type ipv4_addr
        flags dynamic
        size 1
    }}
    chain forward {{
        type filter hook forward priority -10; policy accept;
        iifname "lan" udp sport {new} add @switched {{ ip saddr }}
        iifname "lan" udp sport {old} ip saddr @switched drop
        iifname "wan" udp dport {old} ip daddr @switched drop
    }}
}}
""")


def exercise(start, wan, clients, router, binary, relay, *, restart, keep_direct, automatic, permission_cycle,
             profiles, report, repeat):
    with contextlib.ExitStack() as stack:
        log = stack.enter_context(tempfile.TemporaryFile(mode="w+t"))
        home = pwd.getpwuid(int(os.environ["SUDO_UID"])).pw_dir
        server = start(wan, "turnserver", "-n", "--no-tls", "--no-tcp",
                       "--no-tcp-relay", "--no-multicast-peers", "--log-file=stdout", "--pidfile=",
                       "--realm=pace.test", "--lt-cred-mech", "--user=pace:lab-only",
                       "--listening-ip=192.0.2.1", "--relay-ip=192.0.2.1", "--min-port=45000",
                       "--max-port=45100", "--max-allocate-lifetime=5", "--relay-threads=1", "-v", output=log)
        for _ in range(50):
            if server.poll() is not None:
                log.seek(0)
                raise RuntimeError(log.read()[-1000:])
            ports = subprocess.check_output(["ip", "netns", "exec", wan, "ss", "-uln"], text=True)
            if "192.0.2.1:3478" in ports:
                break
            time.sleep(.1)
        else:
            raise RuntimeError("coturn startup timed out")

        # Each socket retains its creation namespace after passing the fd.
        # Only the WebSocket and test UI use the browser's loopback.
        with open("/proc/self/ns/net") as original, open("/var/run/netns/" + clients[1]) as target:
            os.setns(target.fileno(), 0)
            try:
                attempts = (2 if permission_cycle else 4) * repeat
                count = attempts * (2 if automatic or restart else 1)
                sockets = [stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM)) for _ in range(count)]
                for sock in sockets:
                    sock.bind(("10.12.0.2", 0))
            finally:
                os.setns(original.fileno(), 0)
        fds = tuple(sock.fileno() for sock in sockets)
        if restart and not keep_direct:
            interrupt(router, sockets)
        args = ["env", "HOME=" + home, "PACE_WEBRTC_LAB_FD=" + " ".join(map(str, fds)),
                "PACE_IO_BACKEND=" + os.environ.get("PACE_IO_BACKEND", "automatic")]
        if relay:
            args.append("PACE_WEBRTC_LAB_RELAY=1")
        if restart:
            args.append("PACE_WEBRTC_RESTART=1")
        if automatic:
            args.append("PACE_WEBRTC_AUTOMATIC=1")
        if permission_cycle:
            args.append("PACE_WEBRTC_PERMISSION_CYCLE=1")
        test = start(clients[0], *args, sys.executable, str(Path(__file__).with_name("webrtc_browser.py")),
                     binary, "--address", "10.12.0.2", "--repeat", str(repeat),
                     *(["--browser", "chromium"] if permission_cycle else []),
                     *(["--profiles"] if profiles else []),
                     *(["--report", str(report)] if report else []), pass_fds=fds, output=None)
        result = test.wait(timeout=repeat * (420 if permission_cycle else 180))
        time.sleep(.25)
        server.terminate()
        # coturn shutdown can take over five seconds after the last successful
        # transfer. Keep this wait separate from all protocol deadlines.
        server.wait(timeout=15)
        log.seek(0)
        output = log.read()
        if result:
            raise RuntimeError("browser test failed\n" + output[-1500:])
        if relay or restart or automatic:
            events = [line for line in output.splitlines() if "lifetime=" in line]
            created = sum("allocation new" in line for line in events)
            releases = sum("lifetime=0 " in line for line in events)
            refreshed = sum("allocation refreshed" in line for line in events) - releases
            summary = f"TURN lifecycle {created=} {refreshed=} {releases=}"
            print(summary, flush=True)
            if created != attempts or (relay and not automatic and refreshed < attempts // 2) or releases != attempts:
                raise RuntimeError(summary + "\n" + "\n".join(events[-10:]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    path = parser.add_mutually_exclusive_group()
    path.add_argument("--relay", action="store_true")
    path.add_argument("--restart", action="store_true", help="Migrate both offer directions from direct to TURN")
    parser.add_argument("--weak", action="store_true")
    parser.add_argument("--profiles", action="store_true",
                        help="Verify all ordered, unordered and partial-delivery echoes over the selected ICE path")
    parser.add_argument("--keep-direct", action="store_true", help="Leave the previous path usable during restart")
    parser.add_argument("--automatic", action="store_true", help="Supply both paths. Combine with --relay to block direct UDP")
    parser.add_argument("--permission-cycle", action="store_true", help="With --relay, send again after 305 s on Chromium")
    parser.add_argument("--report", type=Path, help="Write per-attempt browser timings as the invoking user")
    parser.add_argument("--repeat", type=int, default=1, choices=range(1, 11),
                        help="Repeat each browser and offer direction, with fresh sockets for every ICE path")
    options = parser.parse_args()
    if options.automatic and options.restart:
        parser.error("automatic checks and the restart control use different socket layouts")
    if options.permission_cycle and (not options.relay or options.automatic):
        parser.error("--permission-cycle requires a forced --relay")
    if options.keep_direct and not options.restart:
        parser.error("--keep-direct requires --restart")
    browser = partial(exercise, restart=options.restart, keep_direct=options.keep_direct,
                      automatic=options.automatic, permission_cycle=options.permission_cycle, profiles=options.profiles,
                      report=options.report, repeat=options.repeat)
    lab(str(options.binary.resolve()), browser=browser, relay=options.relay, weak=options.weak)
