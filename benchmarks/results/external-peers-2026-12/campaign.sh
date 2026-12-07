#!/bin/sh
# Run on the controller after syncing and building. NAS points to the lock-taking wrapper.
set -eu
nas=${NAS:-nas.sh}
rev=bb662d2a06cf3984210140938697e0196d88d788
driver=benchmarks/results/external-2026-12/run.py
root=build/results
bin=build/external/linux/x86_64/releasedbg
measure() {
    "$nas" bench compare ". benchmarks/results/external-2026-12/cache-env.sh; export PACE_IO_BACKEND=epoll; $1"
}
run_suite() {
    suite=$1
    log=$2
    shift 2
    measure "mkdir -p $root; echo '$log start' \$(date -u +%FT%TZ) \$(cat /proc/loadavg) >> $root/status;
        python3 $driver $suite $root/$suite --commit $rev $* > $root/$log.log 2>&1;
        rc=\$?; echo '$log exit='\$rc \$(date -u +%FT%TZ) >> $root/status; exit \$rc" || {
        # The ledger records individual failures. Abort on driver/setup errors.
        "$nas" run "test -s compare/$root/$suite/summary.csv"
    }
}
for mode in h1 h1-tls h2 h2-tls; do
    run_suite http http-$mode --http-mode "$mode"
done
for suite in h3 tls quic; do
    run_suite "$suite" "$suite"
done
measure "unset PACE_IO_BACKEND; python3 scripts/run_gateway_benchmarks.py --pace $bin/pace_http_gateway --nginx /usr/sbin/nginx --load $bin/pace_http_load --output $root/gateway.json >$root/gateway.log 2>&1"
for suite in tcp ws; do
    run_suite "$suite" "$suite"
done
# Keep original attempts and retry entire failed cases under separate locks.
for suite in http h3 tls quic tcp ws; do
    failed=$("$nas" run "cd compare && python3 -c 'import json,sys; rows=map(json.loads,open(sys.argv[1])); print(*sorted({\"-\".join(map(str,r[\"case\"])) for r in rows if \"error\" in r}))' $root/$suite/trials.jsonl")
    for name in $failed; do
        measure "python3 $driver $suite $root/retries/$suite/$name --case $name --commit $rev >$root/retry-$name.log 2>&1" || {
            "$nas" run "test -s compare/$root/retries/$suite/$name/summary.csv"
        }
    done
done
"$nas" run "echo done >> compare/$root/status"
