#!/bin/sh
# From the project root. All arguments after the output directory describe
# the intended build, independently of the metadata reported by the binary.
set -eu
binary=${1:?pass a paced executable}
out=${2:?pass the output directory}
shift 2
archive=$(python3 scripts/package_paced.py "$binary" --output "$out")
name=$(basename "$archive")
(
    cd "$out"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -c "$name.sha256"
    else
        shasum -a 256 -c "$name.sha256"
    fi
)
unpacked=$(mktemp -d "${TMPDIR:-/tmp}/paced-test.XXXXXX")
trap 'rm -rf "$unpacked"' EXIT
tar -xzf "$archive" -C "$unpacked"
bundle="$unpacked/${name%.tar.gz}"
"$bundle/paced" check -c "$bundle/pace.toml"
python3 tests/gateway/paced.py "$bundle/paced" --bundle "$bundle" "$@"
