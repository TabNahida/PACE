#!/bin/sh
# QUIC transport with the test-CA-only probe (e9c029cf): alternating suite runs and page-fault profiles.
set -u
L=$HOME/pace-bench/rc1-logs; P=$HOME/pace-bench/rc1-followup
R=$HOME/pace-bench/pace-1.0.0-rc.1; O=$HOME/pace-bench/pace-0.6.1
RD=$HOME/pace-bench/pace-1.0.0-rc.1-dbg; OD=$HOME/pace-bench/pace-0.6.1-dbg; D=build/dbg/linux/x86_64/releasedbg
LABEL="Debian 13 KVM guest, 16 vCPU Xeon E5-2683 v4, 31 GiB, idle"
ulimit -n 65536
exec 9>$HOME/pace-bench/.lock
flock 9
cp $L/quic_transport.cpp $R/benchmarks/quic_transport.cpp; cp $L/quic_transport.cpp $RD/benchmarks/quic_transport.cpp
(cd $R && xmake build -P . pace_quic_transport) > $L/build-quic.log 2>&1
(cd $RD && xmake build -P . pace_quic_transport) >> $L/build-quic.log 2>&1
sleep 20
echo "start $(date -u +%FT%TZ) $(uptime)" > $L/status4
cd $R
for run in v0.6.1:$O 1.0.0-rc.1:$R v0.6.1-repeat:$O 1.0.0-rc.1-repeat:$R; do
  name=${run%%:*}; src=${run#*:}
  python3 scripts/run_baseline.py --source $src --build-dir $src/build/baseline --output $P/quic-transport-test-ca/$name \
      --label "$LABEL" --repeats 5 --suites quic_transport >> $L/session4.log 2>&1
done
for v in v0.6.1:$OD 1.0.0-rc.1:$RD; do
  name=${v%%:*}; dir=${v#*:}
  (cd $dir && PACE_IO_BACKEND=epoll PACE_QUIC_UDP=offload PACE_URING_MODE=completion \
      perf record -q -e page-faults -c 1 -g -o $P/perf/quic-faults-all-$name.data -- $D/pace_quic_transport latency > $P/perf/quic-latency-all-$name.csv 2>&1)
  perf report -q --stdio --children --sort sym -g none --percent-limit 3 -i $P/perf/quic-faults-all-$name.data > $P/perf/quic-faults-all-$name.txt 2>&1
done
echo "done $(date -u +%FT%TZ)" >> $L/status4
