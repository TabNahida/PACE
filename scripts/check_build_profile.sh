#!/bin/sh
# Run in a clean source checkout. The default profile deliberately has no
# feature switches. Override PACE_BUILD_JOBS for local testing.
set -eu
profile=${1:?choose default, p2p, gateway-min, gateway-h2 or http-regex}
out=build/check-"$profile"
case "$profile" in
    default) set -- ;;
    http-regex) set -- --http_regex=y --http2=y --examples=n ;;
    p2p) set -- --p2p=y --http1=n --websocket=n --examples=n ;;
    gateway-min) set -- --http1=y --websocket=n --tls=n --dns=n --examples=n ;;
    gateway-h2) set -- --tls=y --http2=y --http3=n --dns=y --examples=n ;;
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
    http-regex)
        test -x "$bin/pace_http_extended_tests"
        "$bin/pace_http_extended_tests" --list-test-cases | grep '^HTTP regex routes '
        ;;
    default)
        test -x "$bin/pace_http_app_tests"
        test -x "$bin/pace_http_services_tests"
        test -x "$bin/pace_websocket_tests"
        test ! -e "$bin/libpace_crypto.a"
        test ! -e "$bin/libpace_p2p.a"
        ;;
    p2p)
        test -x "$bin/pace_p2p_tests"
        test ! -e "$bin/libpace_tls.a"
        test ! -e "$bin/libpace_webrtc.a"
        test ! -e "$bin/libpace_dns.a"
        test ! -e "$bin/libpace_http1.a"
        ;;
    gateway-*)
        test -x "$bin/pace_http_app_tests"
        test -x "$bin/pace_http_services_tests"
        test ! -e "$bin/libpace_http3.a"
        if [ "$profile" = gateway-min ]; then
            test ! -e "$bin/libpace_crypto.a"
            test ! -e "$bin/libpace_tls.a"
        else
            test -x "$bin/pace_http2_tests"
            test -e "$bin/libpace_tls.a"
        fi
        ;;
esac
