#!/bin/sh
set -u
L=$HOME/pace-bench/rc1-logs
ulimit -n 65536
exec 9>$HOME/pace-bench/.lock
flock -s 9
cd $HOME/pace-bench/pace-1.0.0-rc.1 && xmake build -P . pace_websocket_bench > $L/build-ws.log 2>&1; echo "ws=$?" > $L/builds2.status
for t in pace-1.0.0-rc.1-dbg pace-0.6.1-dbg; do
  cd $HOME/pace-bench/$t && xmake f -P . -c -m releasedbg -o build/dbg --quic=y --http1=y --websocket=y --protocol_benchmarks=y --components=y --scaling=y --tests=n --examples=n < /dev/null > $L/config-$t.log 2>&1
  xmake -P . -j 16 > $L/build-$t.log 2>&1; echo "$t=$?" >> $L/builds2.status
done
echo done >> $L/builds2.status
