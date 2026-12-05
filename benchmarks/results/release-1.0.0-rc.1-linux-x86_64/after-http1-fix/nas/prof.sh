#!/bin/bash
# prof.sh VARIANT EVENT: perf record of the plain origin handler under load.
cd $HOME/pace-bench
B=build/rd/linux/x86_64/releasedbg
LOAD=$HOME/pace-bench/new/$B/pace_http_load
v=$1
port=$((20000 + RANDOM % 20000))
PACE_IO_BACKEND=epoll taskset -c 2 $HOME/pace-bench/$v/$B/pace_http_gateway origin $port 1 - 0 4096 > /dev/null 2>&1 &
pid=$!
sleep 1
perf record -q -e $2 -c ${PERIOD:-20000} -p $pid -o perf-$v.data 2>/dev/null &
rec=$!
sleep 0.3
taskset -c 11 $LOAD $port 32 5000 200 4096 > /dev/null 2>&1
kill -INT $rec; wait $rec 2>/dev/null
kill -KILL $pid; wait $pid 2>/dev/null
perf report -i perf-$v.data --no-children --sort dso,sym --stdio 2>/dev/null | grep -v '^#' | grep -v '^$' | head -${3:-40}
