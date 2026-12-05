#!/bin/sh
# Gateway confirmation: release frontends, one worker, nine rotations, no profiler attached.
set -u
L=$HOME/pace-bench/rc1-logs; P=$HOME/pace-bench/rc1-followup
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1; B=build/baseline/linux/x86_64/release
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
sleep 20
cd $R
echo "start $(date -u +%FT%TZ) $(uptime)" > $L/status5
python3 scripts/run_gateway_benchmarks.py --pace $R/$B/pace_http_gateway --nginx /usr/sbin/nginx \
    --load $R/$B/pace_http_load --baseline $O/$B/pace_http_gateway --backends epoll,baseline --repeats 9 \
    --scenarios proxy_cached,static,proxy --workers 1 --output $P/gateway-confirm-1-worker.json > $L/gateway-confirm.log 2>&1
echo "done exit=$? $(date -u +%FT%TZ) $(uptime)" >> $L/status5
