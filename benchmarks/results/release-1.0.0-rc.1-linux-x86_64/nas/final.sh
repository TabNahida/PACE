#!/bin/sh
# After the cache-hit fix (eb69568f): paired gateway runs against 0.6.1 and rc.1, the plain HTTP/1 path, and the
# reactor-local cache copy. Exclusive bench lock throughout.
set -u
L=$HOME/pace-bench/rc1-logs; F=$HOME/pace-bench/rc1-fix/final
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
for base in v0.6.1:$O rc1:$R; do
  name=${base%%:*}; dir=${base#*:}
  python3 scripts/run_gateway_benchmarks.py --pace $X/$B/pace_http_gateway --origin $R/$B/pace_http_gateway \
      --nginx /usr/sbin/nginx --load $R/$B/pace_http_load --baseline $dir/$B/pace_http_gateway --backends epoll,baseline \
      --repeats 15 --scenarios proxy_cached,static --workers 1 --output $F/gateway-fix-vs-$name.json > $F/gateway-fix-vs-$name.log 2>&1
  echo "gateway vs $name exit=$? $(date -u +%FT%TZ) $(uptime)" >> $F/status
done
python3 $L/plain_h1.py $F/plain-h1.jsonl 9 v0.6.1=$O/$B/pace_http_gateway 1.0.0-rc.1=$R/$B/pace_http_gateway fix=$X/$B/pace_http_gateway > $F/plain-h1.log 2>&1
echo "plain exit=$? $(date -u +%FT%TZ) $(uptime)" >> $F/status
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_gateway_components 1.0.0-rc.1=$R/$B/pace_gateway_components -- local 1 200000 > $F/gateway-components-rc1.jsonl
python3 $L/paired.py 15 1.0.0-rc.1=$R/$B/pace_gateway_components fix=$X/$B/pace_gateway_components -- local 1 200000 > $F/gateway-components-fix.jsonl
echo "done $(date -u +%FT%TZ) $(uptime)" >> $F/status
