#!/bin/sh
# Run on the controller after syncing and building. NAS points to the lock-taking wrapper.
#
# `campaign.sh` measured every suite at bb662d2a in the synced directory `compare`. The published TLS table
# comes from a later session on the same day, `campaign.sh tls`: a fresh sync of 94d9c5a6 named `tlsaws`, with
# the pace, pace-aws and rust build stages, measured only the TLS suite with the PACE + AWS-LC server added.
set -eu
nas=${NAS:-nas.sh}
if [ "${1:-}" = tls ]; then
    name=tlsaws
    rev=94d9c5a653811673b1a43ec1d770ba7e22c0cff4
else
    name=compare
    rev=bb662d2a06cf3984210140938697e0196d88d788
fi
driver=benchmarks/results/external-2026-12/run.py
root=build/results
bin=build/external/linux/x86_64/releasedbg
measure() {
    "$nas" bench "$name" ". benchmarks/results/external-2026-12/cache-env.sh; export PACE_IO_BACKEND=epoll; $1"
}
run_suite() {
    suite=$1
    log=$2
    shift 2
    measure "mkdir -p $root; echo '$log start' \$(date -u +%FT%TZ) \$(cat /proc/loadavg) >> $root/status;
        python3 $driver $suite $root/$suite --commit $rev $* > $root/$log.log 2>&1;
        rc=\$?; echo '$log exit='\$rc \$(date -u +%FT%TZ) >> $root/status; exit \$rc" || {
        # The ledger records individual failures. Abort on driver/setup errors.
        "$nas" run "test -s $name/$root/$suite/summary.csv"
    }
}
if [ "$name" = tlsaws ]; then
    suites=tls
    run_suite tls tls
else
    suites="http h3 tls quic tcp ws"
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
fi
# Keep original attempts and retry entire failed cases under separate locks.
for suite in $suites; do
    failed=$("$nas" run "cd $name && python3 -c 'import json,sys; rows=map(json.loads,open(sys.argv[1])); print(*sorted({\"-\".join(map(str,r[\"case\"])) for r in rows if \"error\" in r}))' $root/$suite/trials.jsonl")
    for label in $failed; do
        measure "python3 $driver $suite $root/retries/$suite/$label --case $label --commit $rev >$root/retry-$label.log 2>&1" || {
            "$nas" run "test -s $name/$root/retries/$suite/$label/summary.csv"
        }
    done
done
"$nas" run "echo done >> $name/$root/status"
