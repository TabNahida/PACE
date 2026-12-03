#!/bin/sh
# Run from the synced repository root with nas.sh build.
set -eu

benchmarks=benchmarks/results/external-2026-12
export XMAKE_GLOBALDIR="$PWD/xmake-state"
export TMPDIR="$PWD/build/tmp"
mkdir -p peers "$TMPDIR"

case ${1:-all} in
all|pace)
    xmake f -P . -c -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/external \
        --tls=y --dns=y --quic=y --http2=y --http3=y --proxy=y --uring=y --tests=n --examples=n \
        --protocol_benchmarks=y -y
    xmake -P . -j 6 -y
    g++-14 -std=c++20 -O3 -g "$benchmarks/tls_client.cpp" -lssl -lcrypto -o build/external/tls_client
    ;;
peers) ;;
*) echo "usage: $0 [all|pace|peers]" >&2; exit 2 ;;
esac

if [ "${1:-all}" = pace ]; then
    exit
fi

configure() {
    peer=$1
    shift
    cmake -S "peers/$peer" -B "peers/$peer/build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14 "$@"
}

git clone --filter=blob:none --no-checkout https://github.com/h2o/h2o.git peers/h2o
git -C peers/h2o checkout --detach 18a1f0f0d08eafc648af9373b088a364ed29e61b
git -C peers/h2o submodule update --init --recursive
configure h2o -DWITH_MRUBY=OFF
cmake --build peers/h2o/build --target h2o -j 4

git clone --depth 1 --branch v2.6.3 https://github.com/microsoft/msquic.git peers/msquic
test "$(git -C peers/msquic rev-parse HEAD)" = 16ca4d8d785d34fb22285e7c652e477ac16475a5
git -C peers/msquic rev-parse HEAD
python3 "$benchmarks/prepare_msquic.py" peers/msquic
configure msquic -DQUIC_TLS_LIB=openssl -DQUIC_USE_EXTERNAL_OPENSSL=ON \
    -DQUIC_BUILD_PERF=ON -DQUIC_ENABLE_LOGGING=OFF
cmake --build peers/msquic/build --target secnetperf -j 4

git clone --depth 1 --branch v1.26.0 https://github.com/ngtcp2/ngtcp2.git peers/ngtcp2
test "$(git -C peers/ngtcp2 rev-parse HEAD)" = 6a22a4d7a111f6b52391910e40ad3681a09cfb9c
git -C peers/ngtcp2 rev-parse HEAD
configure ngtcp2 -DENABLE_OPENSSL=ON -DBUILD_TESTING=OFF
cmake --build peers/ngtcp2/build -j 4

git clone --depth 1 --branch 0.30.1 https://github.com/cloudflare/quiche.git peers/quiche
test "$(git -C peers/quiche rev-parse HEAD)" = 7ccccc7b7f4bd4ec6bc70219fdbe491024f5cb0b
git -C peers/quiche rev-parse HEAD
if command -v rustc >/dev/null && command -v cargo >/dev/null; then
    (cd peers/quiche && CARGO_HOME="$PWD/../cargo-cache" cargo build --locked --release -p quiche_apps)
else
    echo "Skipped quiche build: this host has no Rust compiler and Cargo."
fi
