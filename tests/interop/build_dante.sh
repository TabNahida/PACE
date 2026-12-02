#!/bin/sh
# Build the same GSS-enabled SOCKS server for Linux and WSL.
set -eu
wsl1=${1:-}

src=$(mktemp -d)
trap 'rm -rf "$src"' EXIT
cd "$src"
curl -fsSLO https://www.inet.no/dante/files/dante-1.4.4.tar.gz
echo '1973c7732f1f9f0a4c0ccf2c1ce462c7c25060b25643ea90f9b98f53a813faec  dante-1.4.4.tar.gz' | sha256sum -c -
tar -xzf dante-1.4.4.tar.gz
cd dante-1.4.4
./configure --disable-client --with-gssapi --with-krb5-config=/usr/bin/krb5-config
grep -qx '#define HAVE_GSSAPI 1' include/autoconf.h
if [ "$wsl1" = "--wsl1" ]; then
    # WSL 1 can deliver incompatible UDP timestamp control messages. Dante
    # asserts on their level/type, so compile out this optional receive path.
    sed -i 's/^#define HAVE_SO_TIMESTAMP 1$/#define HAVE_SO_TIMESTAMP 0/' include/autoconf.h
    if grep -qx '#define HAVE_SO_TIMESTAMP 1' include/autoconf.h; then
        exit 1
    fi
fi
make -j4
install -m 755 sockd/sockd /usr/local/bin/sockd
