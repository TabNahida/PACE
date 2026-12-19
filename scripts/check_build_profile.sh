#!/bin/sh
# Run in a clean source checkout. The default profile deliberately has no
# feature switches. Override PACE_BUILD_JOBS and PACE_CURL for local testing.
set -eu
profile=${1:?choose default, p2p, paced-min or paced-h2}
out=build/check-"$profile"
case "$profile" in
    default) set -- ;;
    p2p) set -- --p2p=y --http1=n --websocket=n --examples=n ;;
    paced-min) set -- --paced=y --http1=y --websocket=n --tls=n --dns=n --examples=n ;;
    paced-h2) set -- --paced=y --tls=y --http2=y --http3=n --dns=y --examples=n ;;
    *) echo "Unknown profile: $profile" >&2; exit 2 ;;
esac
xmake f -c -m release -o "$out" -y "$@"
xmake build -y -j "${PACE_BUILD_JOBS:-4}"
xmake test -v
# Find only the current profile's binaries, independent of the host architecture.
version=$(find "$out" -name pace_version_tests -type f)
test -x "$version"
bin=$(dirname "$version")
case "$profile" in
    default)
        test -x "$bin/pace_http_app_tests"
        test -x "$bin/pace_http_services_tests"
        test -x "$bin/pace_websocket_tests"
        test ! -e "$bin/libpace_crypto.a"
        test ! -e "$bin/libpace_p2p.a"
        test ! -e "$bin/paced"
        ;;
    p2p)
        test -x "$bin/pace_p2p_tests"
        test ! -e "$bin/libpace_tls.a"
        test ! -e "$bin/libpace_webrtc.a"
        test ! -e "$bin/libpace_dns.a"
        test ! -e "$bin/libpace_http1.a"
        ;;
    paced-*)
        test -x "$bin/pace_http_app_tests"
        test -x "$bin/pace_http_services_tests"
        test ! -e "$bin/libpace_http3.a"
        if [ "$profile" = paced-min ]; then
            test ! -e "$bin/libpace_crypto.a"
            test ! -e "$bin/libpace_tls.a"
            set -- --crypto none
        else
            test -x "$bin/pace_http2_tests"
            set -- --tls --http2 --crypto openssl --curl "${PACE_CURL:-/usr/bin/curl}"
        fi
        sh scripts/check_paced_bundle.sh "$bin/paced" "$out/dist" "$@"
        ;;
esac
