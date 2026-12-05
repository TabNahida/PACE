#!/bin/bash
# ipr.sh NAME ROUNDS: perf stat per validated request of the plain origin handler, one worker, epoll.
cd $HOME/pace-bench
B=build/rd/linux/x86_64/releasedbg
LOAD=$HOME/pace-bench/new/$B/pace_http_load
for r in $(seq 1 $2); do
for v in $1; do
  port=$((20000 + RANDOM % 20000))
  PACE_IO_BACKEND=epoll taskset -c 2 perf stat -x, -o stat-$v-$r.txt -e ${EVENTS:-instructions:u,instructions:k,cycles:u,cycles:k} \
     $HOME/pace-bench/$v/$B/pace_http_gateway origin $port 1 - 0 4096 > /dev/null 2>&1 &
  pid=$!
  sleep 1
  out=$(taskset -c 11 $LOAD $port 32 5000 200 4096 2>&1)
  sleep 0.2
  kill -KILL $(pgrep -P $pid) 2>/dev/null; wait $pid 2>/dev/null
  n=$(echo "$out" | python3 -c 'import sys,json; d=json.loads(sys.stdin.read().strip().splitlines()[-1]); print(d["completed_requests"], round(d["requests_per_second"]))' 2>/dev/null)
  echo "$v $r $n"
  python3 - "$v" "$r" "$n" <<'PY'
import sys
v,r,n=sys.argv[1],sys.argv[2],sys.argv[3]
reqs=float(n.split()[0]) if n else 0
for line in open(f"stat-{v}-{r}.txt"):
    p=line.strip().split(",")
    if len(p)>3 and p[0].replace('.','').isdigit() and reqs:
        print(f"   {p[2]:20s} {float(p[0])/reqs:10.1f}")
PY
done; done
