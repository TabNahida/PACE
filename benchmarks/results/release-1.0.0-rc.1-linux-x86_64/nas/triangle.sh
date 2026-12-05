#!/bin/sh
# Pinned one-worker cached-proxy triangle: fix vs rc.1, fix vs 0.6.1 and rc.1 vs 0.6.1, two passes, nine rotations
# each. Frontend on CPU 2, origins on 6-7 and 8-9, load generator on 11. Exclusive bench lock.
set -u
F=$HOME/pace-bench/rc1-fix/triangle
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1; X=$HOME/pace-bench/pace-fix
B=build/baseline/linux/x86_64/release
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
mkdir -p $F
sleep 30
cd $R
echo "start $(date -u +%FT%TZ) $(uptime)" > $F/status
for pass in 1 2; do
  for pair in fix-vs-rc1:$X:$R fix-vs-v0.6.1:$X:$O rc1-vs-v0.6.1:$R:$O; do
    name=${pair%%:*}; rest=${pair#*:}; front=${rest%%:*}; base=${rest#*:}
    python3 scripts/run_gateway_benchmarks.py --pace $front/$B/pace_http_gateway --origin $R/$B/pace_http_gateway \
        --nginx /usr/sbin/nginx --load $R/$B/pace_http_load --baseline $base/$B/pace_http_gateway --backends epoll,baseline \
        --repeats 9 --scenarios proxy_cached --workers 1 --frontend-cpus 2 --origin-cpus 6,7 8,9 --load-cpus 11 \
        --output $F/$name-$pass.json > $F/$name-$pass.log 2>&1
    echo "$name pass $pass exit=$? $(date -u +%FT%TZ) $(uptime)" >> $F/status
  done
done
echo done >> $F/status
