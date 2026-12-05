#!/bin/sh
# Repeat of the final cached-proxy and static comparison against 0.6.1, 15 rotations, same method as final.sh.
set -u
F=$HOME/pace-bench/rc1-fix/final
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1; X=$HOME/pace-bench/pace-fix
B=build/baseline/linux/x86_64/release
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
sleep 30
cd $R
echo "repeat start $(date -u +%FT%TZ) $(uptime)" >> $F/status
python3 scripts/run_gateway_benchmarks.py --pace $X/$B/pace_http_gateway --origin $R/$B/pace_http_gateway \
    --nginx /usr/sbin/nginx --load $R/$B/pace_http_load --baseline $O/$B/pace_http_gateway --backends epoll,baseline \
    --repeats 15 --scenarios proxy_cached,static --workers 1 --output $F/gateway-fix-vs-v0.6.1-repeat.json > $F/gateway-fix-vs-v0.6.1-repeat.log 2>&1
echo "repeat exit=$? $(date -u +%FT%TZ) $(uptime)" >> $F/status
