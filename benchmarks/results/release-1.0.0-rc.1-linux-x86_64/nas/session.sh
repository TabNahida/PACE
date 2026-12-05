#!/bin/sh
# 1.0.0-rc.1 vs 0.6.1 measurement session on the NAS; holds the exclusive bench lock throughout.
set -u
L=$HOME/pace-bench/rc1-logs
R=$HOME/pace-bench/pace-1.0.0-rc.1
O=$HOME/pace-bench/pace-0.6.1
B=build/baseline/linux/x86_64/release
LABEL="Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle"
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
cd $R
echo "start $(date -u +%FT%TZ) $(uptime)" > $L/status
python3 scripts/run_baseline.py --source $R --build-dir $R/build/baseline \
    --output $HOME/pace-bench/release-1.0.0-rc.1-linux-x86_64 --label "$LABEL" --repeats 5 > $L/rc1.log 2>&1
echo "rc1 exit=$? $(date -u +%FT%TZ) $(uptime)" >> $L/status
python3 scripts/run_baseline.py --source $O --build-dir $O/build/baseline \
    --output $HOME/pace-bench/v0.6.1-same-session-linux-x86_64 --label "$LABEL" --repeats 5 \
    --suites runtime_hotpaths,net_hotpaths,components,router,inbox_allocations,tcp_echo,scaling,websocket,http_close,protocol_multiplex,gateway_components,quic_transport > $L/v061.log 2>&1
echo "v061 exit=$? $(date -u +%FT%TZ) $(uptime)" >> $L/status
python3 scripts/run_gateway_benchmarks.py --pace $R/$B/pace_http_gateway --nginx /usr/sbin/nginx \
    --load $R/$B/pace_http_load --baseline $O/$B/pace_http_gateway --backends epoll,baseline,nginx --repeats 5 \
    --output $HOME/pace-bench/gateway-paired-linux-x86_64.json > $L/gateway-paired.log 2>&1
echo "gateway exit=$? $(date -u +%FT%TZ) $(uptime)" >> $L/status
echo done >> $L/status
