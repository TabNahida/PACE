#!/bin/bash
# segs.sh VARIANT: TCP segments per request (both ends on loopback) for the plain origin handler.
cd $HOME/pace-bench
B=build/rd/linux/x86_64/releasedbg
LOAD=$HOME/pace-bench/new/$B/pace_http_load
v=$1
port=$((20000 + RANDOM % 20000))
PACE_IO_BACKEND=epoll taskset -c 2 $HOME/pace-bench/$v/$B/pace_http_gateway origin $port 1 - 0 4096 > /dev/null 2>&1 &
pid=$!
sleep 1
snap() { awk '/^Tcp:/{getline; print $12, $13, $14}' /proc/net/snmp; }
before=$(snap)
out=$(taskset -c 11 $LOAD $port 32 5000 200 4096 2>&1)
after=$(snap)
kill -KILL $pid; wait $pid 2>/dev/null
rps=$(echo "$out" | python3 -c 'import sys,json; d=json.loads(sys.stdin.read().strip().splitlines()[-1]); print(round(d["requests_per_second"]))')
python3 -c "
b=list(map(int,'$before'.split())); a=list(map(int,'$after'.split())); n=165000*1.0
print('$v rps $rps InSegs/req %.2f OutSegs/req %.2f RetransSegs %d' % ((a[0]-b[0])/n,(a[1]-b[1])/n,a[2]-b[2]))"
