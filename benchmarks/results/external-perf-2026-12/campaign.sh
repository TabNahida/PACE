#!/bin/sh
# All comparison suites after the performance campaign, under the exclusive measurement lock.
cd $HOME/pace-bench/integrate
ulimit -n 65536
exec 9>$HOME/pace-bench/.lock
flock 9
d=benchmarks/results/external-2026-12/run.py
rev=72dee849cf54a2e424ba70293beb10c55e63684b
B=build/external/linux/x86_64/releasedbg
R=build/results
rm -rf $R
mkdir -p $R
for s in http h3 tls quic; do
  echo "$s start $(date -u +%FT%TZ) $(cat /proc/loadavg)" >> $R/status
  python3 $d $s $R/$s --commit $rev > $R/$s.log 2>&1
  echo "$s exit=$? $(date -u +%FT%TZ)" >> $R/status
done
echo "gateway start $(date -u +%FT%TZ) $(cat /proc/loadavg)" >> $R/status
python3 scripts/run_gateway_benchmarks.py --pace $B/pace_http_gateway --nginx /usr/sbin/nginx --load $B/pace_http_load --output $R/gateway.json > $R/gateway.log 2>&1
echo "gateway exit=$? $(date -u +%FT%TZ)" >> $R/status
echo done >> $R/status
