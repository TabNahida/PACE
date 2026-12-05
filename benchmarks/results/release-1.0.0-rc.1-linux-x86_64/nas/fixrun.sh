#!/bin/sh
# fixrun.sh NAME SCENARIOS REPEATS FRONTEND [WORKERS]: one-worker paired gateway run, FRONTEND (epoll) against the
# 0.6.1 frontend (baseline), with the rc.1 origins and load generator; exclusive bench lock.
set -u
name=$1; scenarios=$2; repeats=$3; frontend=$4; workers=${5:-1}
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1; B=build/baseline/linux/x86_64/release
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
sleep 30
cd $R
echo "$name start $(date -u +%FT%TZ) $(uptime)" >> $HOME/pace-bench/rc1-fix/status
python3 scripts/run_gateway_benchmarks.py --pace $frontend --origin $R/$B/pace_http_gateway --nginx /usr/sbin/nginx \
    --load $R/$B/pace_http_load --baseline $O/$B/pace_http_gateway --backends epoll,baseline --repeats $repeats \
    --scenarios $scenarios --workers $workers --output $HOME/pace-bench/rc1-fix/$name.json > $HOME/pace-bench/rc1-fix/$name.log 2>&1
echo "$name exit=$? $(date -u +%FT%TZ) $(uptime)" >> $HOME/pace-bench/rc1-fix/status
