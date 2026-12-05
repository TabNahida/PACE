#!/bin/sh
# WebSocket 16 KiB profiles of the symbolized builds (rc.1 probe validates through a view, like 0.6.1).
set -u
L=$HOME/pace-bench/rc1-logs; P=$HOME/pace-bench/rc1-followup/perf
RD=$HOME/pace-bench/pace-1.0.0-rc.1-dbg; OD=$HOME/pace-bench/pace-0.6.1-dbg; D=build/dbg/linux/x86_64/releasedbg
exec 9>$HOME/pace-bench/.lock
flock 9
for v in v0.6.1:$OD 1.0.0-rc.1:$RD; do
  name=${v%%:*}; dir=${v#*:}
  for t in 1 2 3; do
    perf stat -x, -e task-clock,cycles,instructions,context-switches -o $P/stat-websocket-16k-$name-$t.csv -- \
        $dir/$D/pace_websocket_bench --bytes 16384 --iterations 30000 > $P/websocket-16k-$name-$t.json
  done
  perf record -q -F 4999 -g -o $P/websocket-16k-$name.data -- $dir/$D/pace_websocket_bench --bytes 16384 --iterations 30000 > /dev/null
  perf report -q --stdio --no-children --percent-limit 1 -g none --sort dso,sym -i $P/websocket-16k-$name.data > $P/websocket-16k-$name.txt 2>&1
done
echo done > $L/status3
