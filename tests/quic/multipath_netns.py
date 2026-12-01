"""Run a live QUIC stream over two isolated Linux veth links, then remove the primary link."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import select
import subprocess
import uuid


def ip(*args):
    subprocess.run(["ip", *args], check=True)


def peer(stack, namespace, executable, role, *args):
    proc = subprocess.Popen(["ip", "netns", "exec", namespace, executable, "--netns-" + role, *args],
                            text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def stop():
        if proc.poll() is None:
            proc.kill()
        proc.wait()

    stack.callback(stop)
    return proc


def expect(proc, marker):
    if not select.select([proc.stdout], [], [], 15)[0] or proc.stdout.readline().strip() != marker:
        raise RuntimeError(f"peer did not report {marker}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native_tests", type=Path)
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("requires root for temporary network namespaces")
    token = uuid.uuid4().hex[:8]
    client, server = ("pace-" + token + side for side in ("c", "s"))
    with ExitStack() as cleanup:
        for ns in (client, server):
            ip("netns", "add", ns)
            cleanup.callback(ip, "netns", "del", ns)
            ip("-n", ns, "link", "set", "lo", "up")
        for index, subnet in enumerate(("192.0.2", "198.51.100")):
            # Create the pair directly inside the two namespaces.
            link = "path" + str(index)
            ip("-n", client, "link", "add", link, "type", "veth", "peer", "name", link, "netns", server)
            for ns, host in ((client, 1), (server, 2)):
                ip("-n", ns, "addr", "add", f"{subnet}.{host}/24", "dev", link)
                ip("-n", ns, "link", "set", link, "up")
        listener = peer(cleanup, server, args.native_tests.resolve(), "server")
        expect(listener, "listening")
        index = subprocess.check_output(
            ["ip", "netns", "exec", client, "cat", "/sys/class/net/path1/ifindex"], text=True).strip()
        dialer = peer(cleanup, client, args.native_tests.resolve(), "client", index)
        expect(dialer, "validated")
        ip("-n", client, "link", "set", "path0", "down")
        dialer.stdin.write("down\n")
        dialer.stdin.flush()
        for proc in (dialer, listener):
            if proc.wait(timeout=20):
                raise RuntimeError("QUIC peer failed during link failover")
    print("One stream survived physical link loss and retired path 0.")


if __name__ == "__main__":
    main()
