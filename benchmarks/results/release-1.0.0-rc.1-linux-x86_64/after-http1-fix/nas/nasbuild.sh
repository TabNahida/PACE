#!/bin/sh
cd $HOME/pace-bench
for t in new old; do
  (cd $t && xmake f -P . -c -y -m releasedbg -o build/rd --tls=y --benchmarks=y --protocol_benchmarks=y --tests=n --examples=n < /dev/null > ../cfg-$t.log 2>&1 && xmake build -P . -j 16 pace_http_gateway > ../build-$t.log 2>&1 && xmake build -P . -j 16 pace_http_load >> ../build-$t.log 2>&1; echo "$t=$?" >> ../build.status) 
done
echo done >> build.status
