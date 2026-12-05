#!/bin/bash
# modes.sh ROUNDS VARIANT...: one-worker frontend CPU per request (task-clock) for origin, static and cached proxy.
cd $HOME/pace-bench
B=build/rd/linux/x86_64/releasedbg
LOAD=$HOME/pace-bench/new/$B/pace_http_load
mkdir -p www && head -c 4096 /dev/zero | tr '\0' x > www/data.bin
upport=$((40000 + RANDOM % 10000))
PACE_IO_BACKEND=epoll taskset -c 6-7 $HOME/pace-bench/new/$B/pace_http_gateway origin $upport 1 - 0 4096 > /dev/null 2>&1 &
up=$!
sleep 1
for r in $(seq 1 $1); do
 for mode in origin static proxy; do
  shift_list=("${@:2}")
  for v in "${shift_list[@]}"; do
   case $mode in
     origin) args="origin PORT 1 - 0 4096";;
     static) args="static PORT 1 $HOME/pace-bench/www 1048576 4096";;
     proxy) args="proxy PORT 1 http://127.0.0.1:$upport 1048576 4096";;
   esac
   port=$((20000 + RANDOM % 20000))
   PACE_IO_BACKEND=epoll taskset -c 2 perf stat -x, -o st.txt -e ${EVENTS:-task-clock} $HOME/pace-bench/$v/$B/pace_http_gateway ${args/PORT/$port} > /dev/null 2>&1 &
   pid=$!
   sleep 1
   out=$(taskset -c 11 $LOAD $port 32 5000 200 4096 2>&1)
   kill -KILL $(pgrep -P $pid) 2>/dev/null; wait $pid 2>/dev/null
   python3 - "$mode" "$v" "$r" "$out" <<'PY'
import sys, json
mode, v, r, out = sys.argv[1:5]
try:
    d = json.loads(out.strip().splitlines()[-1])
except Exception:
    print(mode, v, r, "load failed:", out[-200:]); sys.exit()
n = d["completed_requests"] + 200 * 32
vals = {}
for l in open("st.txt"):
    p = l.strip().split(",")
    if len(p) > 3 and p[0].replace(".", "").isdigit():
        vals[p[2]] = float(p[0])
parts = " ".join(f"{k} {v / n:8.1f}" for k, v in vals.items() if k != "task-clock")
cpu = vals.get("task-clock")
print(f"{mode:7s} {v:4s} {r} rps {d['requests_per_second']:9.0f} " + (f"cpu_us/req {cpu * 1000 / n:6.2f} " if cpu else "") + parts)
PY
  done
 done
done
kill -KILL $up
