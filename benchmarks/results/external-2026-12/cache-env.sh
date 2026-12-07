# Source from the synced repository root before building or measuring.
export CARGO_HOME="$PWD/build/cache/cargo"
export GOPATH="$PWD/build/cache/go"
export GOMODCACHE="$PWD/build/cache/gomod"
export GOCACHE="$PWD/build/cache/gobuild"
export npm_config_cache="$PWD/build/cache/npm"
export XDG_CACHE_HOME="$PWD/build/cache/xdg"
export XDG_CONFIG_HOME="$PWD/build/cache/config"
export GOENV=off GOTOOLCHAIN=local GOTELEMETRY=off
export TMPDIR="$PWD/build/tmp"
mkdir -p "$TMPDIR"
