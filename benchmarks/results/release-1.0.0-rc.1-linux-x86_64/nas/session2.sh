#!/bin/sh
# Follow-up measurements and profiles; exclusive bench lock throughout.
set -u
L=$HOME/pace-bench/rc1-logs; P=$HOME/pace-bench/rc1-followup
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1
RD=$HOME/pace-bench/pace-1.0.0-rc.1-dbg; OD=$HOME/pace-bench/pace-0.6.1-dbg
B=build/baseline/linux/x86_64/release; D=build/dbg/linux/x86_64/releasedbg
LABEL="Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle"
ulimit -n 65536
export TMPDIR=$R/build/tmp
exec 9>$HOME/pace-bench/.lock
flock 9
mkdir -p $P/perf
echo "start $(date -u +%FT%TZ) $(uptime)" > $L/status2
cd $R
for run in v0.6.1:$O 1.0.0-rc.1:$R v0.6.1-repeat:$O 1.0.0-rc.1-repeat:$R; do
  name=${run%%:*}; src=${run#*:}
  python3 scripts/run_baseline.py --source $src --build-dir $src/build/baseline --output $P/websocket-without-copy/$name \
      --label "$LABEL" --repeats 5 --suites websocket >> $L/session2.log 2>&1
  python3 scripts/run_baseline.py --source $src --build-dir $src/build/baseline --output $P/http-close/$name \
      --label "$LABEL" --repeats 5 --suites http_close >> $L/session2.log 2>&1
done
echo "suites $(date -u +%FT%TZ) $(uptime)" >> $L/status2
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_components 1.0.0-rc.1=$R/$B/pace_components -- --component yield --iterations 100000 --warmup 5000 --depth 4 --batch 256 --trial 1 > $P/components-yield.jsonl
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_components 1.0.0-rc.1=$R/$B/pace_components -- --component post --iterations 100000 --warmup 5000 --depth 4 --batch 256 --trial 1 > $P/components-post.jsonl
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_components 1.0.0-rc.1=$R/$B/pace_components -- --component await_chain --iterations 100000 --warmup 5000 --depth 4 --batch 256 --trial 1 > $P/components-await_chain.jsonl
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_components 1.0.0-rc.1=$R/$B/pace_components -- --component lazy_task --iterations 100000 --warmup 5000 --depth 4 --batch 256 --trial 1 > $P/components-lazy_task.jsonl
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_components 1.0.0-rc.1=$R/$B/pace_components -- --component zero_timer --iterations 100000 --warmup 5000 --depth 4 --batch 256 --trial 1 > $P/components-zero_timer.jsonl
python3 $L/paired.py 15 v0.6.1=$O/$B/pace_gateway_components 1.0.0-rc.1=$R/$B/pace_gateway_components -- local 1 200000 > $P/gateway-components-local-1.jsonl
echo "paired $(date -u +%FT%TZ) $(uptime)" >> $L/status2
for f in $OD/$D/*.sym $RD/$D/*.sym; do perf buildid-cache -a $f; done
for v in v0.6.1:$OD 1.0.0-rc.1:$RD; do
  name=${v%%:*}; dir=${v#*:}
  for c in yield post await_chain; do
    perf stat -x, -e task-clock,cycles,instructions,branches,branch-misses -o $P/perf/stat-$c-$name.csv -- \
        $dir/$D/pace_components --component $c --iterations 2000000 --warmup 5000 --depth 4 --batch 256 --trial 1 > /dev/null
    perf record -q -F 4999 -g -o $P/perf/$c-$name.data -- \
        $dir/$D/pace_components --component $c --iterations 2000000 --warmup 5000 --depth 4 --batch 256 --trial 1 > /dev/null 2>&1
    perf report -q --stdio --no-children --percent-limit 1.5 -g none -i $P/perf/$c-$name.data > $P/perf/$c-$name.txt 2>&1
  done
  (cd $dir && PACE_IO_BACKEND=epoll PACE_QUIC_UDP=offload PACE_URING_MODE=completion \
      perf record -q -e page-faults -g -o $P/perf/quic-faults-$name.data -- $D/pace_quic_transport latency > $P/perf/quic-latency-$name.csv 2>&1)
  perf report -q --stdio --no-children --sort dso,sym -g caller,0.5,callee --percent-limit 2 -i $P/perf/quic-faults-$name.data > $P/perf/quic-faults-$name.txt 2>&1
done
python3 $L/gateway_profile.py $P/gateway-profile proxy_cached,static,proxy > $L/gateway-profile.log 2>&1
echo "gateway-profile exit=$? $(date -u +%FT%TZ)" >> $L/status2
echo "perf $(date -u +%FT%TZ) $(uptime)" >> $L/status2
echo done >> $L/status2
