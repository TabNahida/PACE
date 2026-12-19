"""Linux-only dual NAT test. Run via sudo in a disposable VM with iproute2 and nftables."""
import ipaddress
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys


def stun():
    cookie = 0x2112A442
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("192.0.2.1", 3478))
        sock.settimeout(8)
        print("ready", flush=True)
        peers = set()
        while len(peers) < 2:
            packet, (ip, port) = sock.recvfrom(2048)
            if packet[:2] != b"\x00\x01" or packet[4:8] != struct.pack("!I", cookie):
                continue
            mapped = int(ipaddress.ip_address(ip)) ^ cookie
            reply = struct.pack("!HHI12sHHHHI", 0x101, 12, cookie, packet[8:20], 0x20, 8, 1, port ^ 0x2112, mapped)
            sock.sendto(reply, (ip, port))
            peers.add((ip, port))


def read(proc):
    if not select.select([proc.stdout], [], [], 12)[0] or not (line := proc.stdout.readline()):
        raise RuntimeError("peer timed out or closed its pipe")
    return line.strip()


def lab(binary, browser=None, relay=False, weak=False):
    namespaces, children = [], []

    def run(*args, **kwargs):
        subprocess.run(args, check=True, **kwargs)

    def net(name):
        ns = f"pace-{os.getpid()}-{name}"
        run("ip", "netns", "add", ns)
        namespaces.append(ns)
        run("ip", "-n", ns, "link", "set", "lo", "up")
        return ns

    def addr(ns, dev, ip):
        run("ip", "-n", ns, "addr", "add", ip + "/24", "dev", dev)
        run("ip", "-n", ns, "link", "set", dev, "up")

    def start(ns, *args, pass_fds=(), output=subprocess.PIPE):
        command = ["ip", "netns", "exec", ns]
        if "SUDO_UID" in os.environ:
            command.extend(["setpriv", "--reuid", os.environ["SUDO_UID"], "--regid", os.environ["SUDO_GID"],
                            "--clear-groups"])
        child = subprocess.Popen([*command, *args], stdin=subprocess.PIPE, stdout=output, text=True,
                                 pass_fds=pass_fds)
        children.append(child)
        return child

    try:
        wan = net("wan")
        run("ip", "-n", wan, "link", "add", "br0", "type", "bridge")
        addr(wan, "br0", "192.0.2.1")
        clients, routers = [], []
        for i in (2, 3):
            router, client = net(f"r{i}"), net(f"c{i}")
            clients.append(client)
            routers.append(router)
            private, public = f"10.{9+i}.0", f"192.0.2.{i}"
            for dev, other, peer in (("lan", client, "eth0"), ("wan", wan, f"r{i}")):
                run("ip", "-n", router, "link", "add", dev, "type", "veth", "peer", "name", peer, "netns", other)
            run("ip", "-n", wan, "link", "set", f"r{i}", "master", "br0", "up")
            addr(router, "lan", private + ".1")
            addr(router, "wan", public)
            addr(client, "eth0", private + ".2")
            run("ip", "-n", client, "route", "add", "default", "via", private + ".1")
            run("ip", "netns", "exec", router, "sysctl", "-qw", "net.ipv4.ip_forward=1")
            if browser:
                # No route to the other private network. In relay mode even
                # peer public mappings are blocked, only coturn is reachable.
                destinations = "192.0.2.1" if relay else "{ 192.0.2.1, 192.0.2." + str(5 - i) + " }"
                run("ip", "netns", "exec", router, "nft", "-f", "-", text=True, input=f"""
table ip lab {{
    chain input {{
        type filter hook input priority 0; policy accept;
        iifname "wan" meta l4proto udp drop
    }}
    chain forward {{
        type filter hook forward priority 0; policy drop;
        iifname "lan" oifname "wan" ip daddr {destinations} meta l4proto udp accept
        ct state established,related accept
    }}
    chain postrouting {{
        type nat hook postrouting priority srcnat; policy accept;
        oifname "wan" ip saddr {private}.2 meta l4proto udp snat to {public}
    }}
}}
""")
                if weak:
                    run("ip", "netns", "exec", router, "tc", "qdisc", "add", "dev", "wan", "root",
                        "netem", "delay", "25ms", "5ms", "loss", "1%", "reorder", "5%", "seed", str(8100 + i))
                continue
            # Endpoint-independent UDP mapping. No inbound UDP forwarding rule:
            # conntrack must see an outbound packet to this exact peer first.
            tcp = """
    chain prerouting {
        type nat hook prerouting priority dstnat; policy accept;
        iifname "wan" tcp dport 42003 dnat to 10.12.0.2:42003
    }
""" if i == 3 else ""
            inbound = 'iifname "wan" oifname "lan" tcp dport 42003 ct status dnat accept' if i == 3 else ""
            run("ip", "netns", "exec", router, "nft", "-f", "-", text=True, input=f"""
table ip lab {{
    # An early probe belongs to no mapping yet. Drop it before conntrack
    # confirms a local flow that would reserve the reverse SNAT tuple.
    chain input {{
        type filter hook input priority 0; policy accept;
        iifname "wan" udp dport {41000+i} drop
    }}
    {tcp}
    chain forward {{
        type filter hook forward priority 0; policy drop;
        iifname "lan" oifname "wan" udp dport {{ 3478, {41005-i} }} accept
        iifname "lan" oifname "wan" tcp dport 42003 accept
        {inbound}
        ct state established,related accept
    }}
    chain postrouting {{
        type nat hook postrouting priority srcnat; policy accept;
        oifname "wan" ip saddr {private}.2 tcp dport 42003 snat to {public}
        oifname "wan" ip saddr {private}.2 udp sport 1-65535 snat to {public}:{41000+i}
    }}
}}
""")
        if browser:
            return browser(start, wan, clients, routers[1], binary, relay)
        server = start(wan, sys.executable, str(Path(__file__).resolve()), "--stun")
        if read(server) != "ready":
            raise RuntimeError("STUN startup failed")
        peers = [start(ns, binary, name) for ns, name in zip(clients, ("a", "b"))]
        signals = [read(peer) for peer in peers]
        if server.wait(timeout=3):
            raise RuntimeError("STUN did not terminate cleanly")
        for peer, signal in zip(peers, reversed(signals)):
            print(signal, file=peer.stdin, flush=True)
        for peer in peers:
            print(read(peer))
        for peer in peers:
            print("go", file=peer.stdin, flush=True)
        signals = [read(peer) for peer in peers]
        if not all(signal.startswith("direct ") for signal in signals):
            raise RuntimeError("direct datagram transfer failed")
        print("UDP dual NAT consent and bidirectional payload passed with STUN offline")
        for peer, signal in zip(peers, reversed(signals)):
            print(signal.removeprefix("direct "), file=peer.stdin, flush=True)
        for peer in peers:
            if read(peer) != "tcp" or peer.wait(timeout=3):
                raise RuntimeError("direct stream transfer failed")
        print("TCP bidirectional payload passed with one forwarded listener")
    finally:
        for child in children:
            if child.poll() is None:
                child.kill()
            child.wait()
        for ns in reversed(namespaces):
            subprocess.run(["ip", "netns", "del", ns], check=False)


if __name__ == "__main__":
    if sys.argv[1] == "--stun":
        stun()
    else:
        lab(str(Path(sys.argv[1]).resolve()))
