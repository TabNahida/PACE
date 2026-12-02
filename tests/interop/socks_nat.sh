#!/usr/bin/env bash
# Called by CI inside an isolated router network and mount namespace.
set -euo pipefail
peer=$1
client="pace-client-$$"
server="pace-server-$$"
tmp=$(mktemp -d)
cleanup() {
    for ns in "$client" "$server"; do
        ip netns pids "$ns" 2>/dev/null | xargs -r kill || true
        ip netns del "$ns" || true
    done
    rm -rf "$tmp"
}
trap cleanup EXIT
for ns in "$client" "$server"; do
    ip netns add "$ns"
    ip -n "$ns" link set lo up
done
ip link add inner type veth peer name eth0 netns "$client"
ip link add outer type veth peer name eth0 netns "$server"
ip address add 192.0.2.1/30 dev inner
ip address add 198.51.100.1/30 dev outer
ip link set inner up
ip link set outer up
ip -n "$client" address add 192.0.2.2/30 dev eth0
ip -n "$server" address add 198.51.100.2/30 dev eth0
ip -n "$client" link set eth0 up
ip -n "$server" link set eth0 up
ip -n "$client" route add default via 192.0.2.1
sysctl -qw net.ipv4.ip_forward=1
iptables -t nat -A POSTROUTING -s 192.0.2.0/30 -o outer -j MASQUERADE
ip netns exec "$server" python3 -c '
import socket, sys
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
    s.bind(("127.0.0.1", 45432))
    print("ready", flush=True)
    message, source = s.recvfrom(65535)
    s.sendto(message, source)
' >"$tmp/echo" &
ip netns exec "$server" "$peer" nat-server 198.51.100.2 >"$tmp/port" &
for attempt in {1..100}; do
    if [[ -s "$tmp/port" && -s "$tmp/echo" ]]; then break; fi
    sleep 0.05
done
timeout 15 ip netns exec "$client" "$peer" nat-client 198.51.100.2 "$(cat "$tmp/port")"
