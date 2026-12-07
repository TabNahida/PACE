#!/bin/sh
# Run from the synced repository root with nas.sh build.
set -eu

benchmarks=benchmarks/results/external-2026-12
. "$benchmarks/cache-env.sh"
export XMAKE_GLOBALDIR="$PWD/xmake-state"
mkdir -p peers

clone_tag() {
    git clone --depth 1 --branch "$2" "$1" "peers/$3"
    revision=$(git -C "peers/$3" rev-parse HEAD)
    test "$revision" = "$4"
    printf '%s %s\n' "$3" "$revision"
}

build_rust() {
    test "$(rustc --version | cut -d' ' -f2)" = 1.85.1
    cargo build --locked --release -j 4 --target-dir build/rust --manifest-path "$benchmarks/rust/Cargo.toml"
}

case ${1:-all} in
pace-aws)
    # The PACE adapter on AWS-LC, the library rustls uses, for the TLS suite. Its own configuration directory
    # leaves the OpenSSL build of the pace stage as the tree's active configuration.
    export XMAKE_CONFIGDIR="$PWD/build/external-aws/config"
    xmake f -P . -c -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/external-aws --crypto=aws-lc \
        --tls=y --dns=y --quic=y --http2=y --http3=y --proxy=y --uring=y --tests=n --examples=n \
        --websocket=y --benchmarks=y --protocol_benchmarks=y -y
    xmake build -P . -j 6 -y pace_external_peer
    exit
    ;;
rust)
    build_rust
    exit
    ;;
all|pace)
    xmake f -P . -c -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/external \
        --tls=y --dns=y --quic=y --http2=y --http3=y --proxy=y --uring=y --tests=n --examples=n \
        --websocket=y --benchmarks=y --protocol_benchmarks=y -y
    xmake -P . -j 6 -y
    g++-14 -std=c++20 -O3 -g "$benchmarks/tls_client.cpp" -lssl -lcrypto -o build/external/tls_client
    ;;
wide)
    test "$(go env GOVERSION)" = go1.24.4
    test "$(node --version)" = v20.19.2
    test "$(dpkg-query -W -f='${Version}' libboost1.83-dev)" = 1.83.0-4.2
    clone_tag https://github.com/uNetworking/uWebSockets.git v20.81.0 uWebSockets 045bbc11ef4f3ec933c112579d3e8922302a798b
    git -C peers/uWebSockets submodule update --init --depth 1 uSockets
    test "$(git -C peers/uWebSockets/uSockets rev-parse HEAD)" = 86097c490263ab662d62e8e7b541390bdec7d149
    make -C peers/uWebSockets/uSockets -j4 default
    mkdir -p build/external
    g++-14 -std=c++20 -O3 -DNDEBUG -DLIBUS_NO_SSL -Ipeers/uWebSockets/src -Ipeers/uWebSockets/uSockets/src \
        "$benchmarks/uws.cpp" peers/uWebSockets/uSockets/uSockets.a -lz -o build/external/uws
    g++-14 -std=c++20 -O3 -DNDEBUG -pthread "$benchmarks/beast.cpp" -o build/external/beast
    g++-14 -std=c++20 -O3 -pthread "$benchmarks/echo_client.cpp" -o build/external/echo-client
    build_rust
    root=$PWD
    (cd "$benchmarks/go" && go build -mod=readonly -o "$root/build/external/go-peer" .)
    (cd "$benchmarks/node" && npm ci --ignore-scripts --no-audit --no-fund)
    exit
    ;;
peers) ;;
quiche)
    clone_tag https://github.com/cloudflare/quiche.git 0.28.0 quiche a9cb314563a5c13791bd7e5a1e32821e53114e75
    git -C peers/quiche submodule update --init --recursive
    git -C peers/quiche apply "$PWD/$benchmarks/quiche-secnetperf.patch"
    cp "$benchmarks/quiche.Cargo.lock" peers/quiche/Cargo.lock
    cd peers/quiche
    exec cargo build --locked --release -p quiche_apps --no-default-features --bin quiche-server --bin quiche-client -j 4
    ;;
*) echo "usage: $0 [all|pace|pace-aws|peers|quiche|rust|wide]" >&2; exit 2 ;;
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

clone_tag https://github.com/microsoft/msquic.git v2.6.3 msquic 16ca4d8d785d34fb22285e7c652e477ac16475a5
python3 "$benchmarks/prepare_msquic.py" peers/msquic
configure msquic -DQUIC_TLS_LIB=openssl -DQUIC_USE_EXTERNAL_OPENSSL=ON \
    -DQUIC_BUILD_PERF=ON -DQUIC_ENABLE_LOGGING=OFF
cmake --build peers/msquic/build --target secnetperf -j 4

clone_tag https://github.com/ngtcp2/nghttp3.git v1.18.0 nghttp3 dbfc24286138cb0b6490160e7ca87fe1ce6722a0
git -C peers/nghttp3 submodule update --init --recursive
configure nghttp3 -DENABLE_LIB_ONLY=ON -DBUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX="$PWD/peers/nghttp3/local"
cmake --build peers/nghttp3/build -j 4
cmake --install peers/nghttp3/build

clone_tag https://github.com/ngtcp2/ngtcp2.git v1.26.0 ngtcp2 6a22a4d7a111f6b52391910e40ad3681a09cfb9c
git -C peers/ngtcp2 submodule update --init --recursive
git -C peers/ngtcp2 apply "$PWD/$benchmarks/ngtcp2-secnetperf.patch"
configure ngtcp2 -DENABLE_OPENSSL=ON -DBUILD_TESTING=OFF -DCMAKE_PREFIX_PATH="$PWD/peers/nghttp3/local"
cmake --build peers/ngtcp2/build -j 4
