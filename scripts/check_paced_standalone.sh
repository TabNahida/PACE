#!/bin/sh
# Run from the source root with PACE_PACKAGE_REPO pointing to a repo-xmake checkout.
set -eu
export PACE_PACKAGE_SOURCEDIR="$PWD"
export PACE_PACED_PROFILE=${1:?expected minimal or full}
out=${2:?expected a fresh build directory}
shift 2
test -f "${PACE_PACKAGE_REPO:?set PACE_PACKAGE_REPO}/packages/p/pace/xmake.lua"
PACE_PACKAGE_REPO=$(cd "$PACE_PACKAGE_REPO" && pwd)
export PACE_PACKAGE_REPO
case "$PACE_PACED_PROFILE" in
    minimal) set -- --crypto none --expect-features http1 "$@" ;;
    full)
        features=http1,tls,http2,http3,dns
        if [ "$(uname -s)" = Linux ]; then features=$features,io_uring; fi
        set -- --crypto openssl --tls --http2 --http3 --aioquic --expect-features "$features" "$@"
        ;;
    *) echo "expected minimal or full" >&2; exit 2 ;;
esac

# A release with the same version can already be in the user's package cache.
mkdir "$out"
out=$(cd "$out" && pwd)
export XMAKE_PKG_INSTALLDIR="$out/packages"
cp tests/package/paced.lua "$out/xmake.lua"
cp apps/paced/main.cpp apps/paced/observe.cpp apps/paced/observe.hpp "$out/"
(
    cd "$out"
    # Installed headers can expose implementation details that a separate application must avoid.
    private='::[[:space:]]*detail([^[:alnum:]_]|$)|(^|[^[:alnum:]_])detail[[:space:]]*::'
    if grep -nE "$private" main.cpp observe.cpp observe.hpp; then
        echo "paced must use the public PACE API" >&2
        exit 1
    fi
    xmake f -P . -c -m release -y
    xmake build -P . -y paced
)
binary=$(find "$out/build" -type f -name paced)
test -x "$binary"
python3 tests/gateway/paced.py "$binary" "$@"
