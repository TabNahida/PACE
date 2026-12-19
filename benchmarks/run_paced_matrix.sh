#!/bin/sh
# From the repository root on a Linux host with twelve or more available CPUs.
# Pass the directory containing the three PACE executables and a results directory.
set -eu
bin=${1:?pass the release bin directory}
out=${2:?pass a results directory}
scope=${3:---focused}
case "$scope" in
    --quick) sizes="" ;;
    --focused) sizes="4096 65536" ;;
    --full) sizes="4096 64 65536" ;;
    *) echo "expected --quick, --focused or --full" >&2; exit 2 ;;
esac
mkdir -p "$out"
measure() {
    scenario=$1
    case "$scenario" in
        proxy_fixed) peers=epoll,io_uring,nginx,pingora ;;
        proxy_site) peers=paced-epoll,app-epoll,paced-io_uring,app-io_uring,nginx,pingora ;;
        *) exit 2 ;;
    esac
    shift
    python3 scripts/run_gateway_benchmarks.py \
        --pace "$bin/pace_http_gateway" --paced "$bin/paced" --load "$bin/pace_http_load" \
        --nginx /usr/sbin/nginx --pingora benchmarks/pingora/target/release/pingora-peer \
        --frontend-cpus 0,1,2,3 --origin-cpus 4,5 6,7 --load-cpus 8,9,10,11 --load-processes 4 \
        --detailed --seconds 30 --warmup 200 --repeats 5 --resume \
        --scenarios "$scenario" --backends "$peers" "$@"
}

# A short local comparison. Keep it separate from the 30-second reports.
if [ "$scope" = --quick ]; then
    measure proxy_site --backends paced-epoll,paced-io_uring,nginx,pingora \
        --bytes 4096 --connections 32 --workers 4 --seconds 5 --repeats 3 \
        --output "$out/quick.json"
    exit 0
fi

# Short controls to check client and origin CPU headroom before the long trials.
for bytes in $sizes; do
    measure proxy_site --workers 4 --connections 256 --bytes "$bytes" --seconds 3 --repeats 1 \
        --backends paced-epoll,paced-io_uring,nginx --output "$out/headroom4-$bytes.json"
done

# Change one variable at a time from the four-worker, 4 KiB, 32-connection case.
if [ "$scope" = --focused ]; then
    site() {
        measure proxy_site --backends paced-epoll,paced-io_uring,nginx,pingora \
            --bytes "$1" --connections "$2" --workers "$3" --output "$out/site-$1-$2.json"
    }
    site 4096 32 1,4
    site 4096 256 4
    site 65536 32 4
    exit 0
fi

for bytes in 4096 64 65536; do
    for connections in 32 256; do
        for scenario in proxy_site proxy_fixed; do
            measure "$scenario" --bytes "$bytes" --connections "$connections" \
                --output "$out/$scenario-$bytes-$connections.json"
        done
    done
done

# Isolate buffering on the large response with both nginx modes in the same rotation.
measure proxy_site --backends nginx,nginx-stream --bytes 65536 --connections 32 \
    --output "$out/buffering.json"
for workers in 1 4; do
    case "$workers" in
        1) rate=30000 ;;
        4) rate=80000 ;;
    esac
    measure proxy_site --workers "$workers" --rate "$rate" --bytes 4096 --connections 32 \
        --output "$out/rate-$workers.json"
done
