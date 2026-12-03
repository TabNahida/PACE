#!/bin/sh
# Run from a v0.6.1 archive with its own build directory.
set -eu
cp "$1" benchmarks/pace_release_h3.cpp
if ! grep -q 'target("pace_release_h3")' xmake.lua; then
    cat >> xmake.lua <<'LUA'

target("pace_release_h3")
    set_kind("binary")
    add_files("benchmarks/pace_release_h3.cpp")
    add_deps("pace_http3")
target_end()
LUA
fi
xmake f -P . -m releasedbg --cc=gcc-14 --cxx=g++-14 -o build/release \
    --tls=y --http3=y --uring=y --quic_backend=ngtcp2 --tests=n --examples=n -y
xmake -P . -j 6 -y pace_release_h3
