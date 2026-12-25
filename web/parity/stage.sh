#!/bin/sh
# Stage a scratch workspace holding the package plus the two tape members, so the
# repository manifest and published root stay unchanged. Prints the workspace path.
set -eu
repo=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
ws=${1:?usage: stage.sh <scratch-dir>}
rm -rf "$ws"
mkdir -p "$ws/tape_wasm" "$ws/tape_native"
cp "$repo"/sound/*.hirsel "$ws/"
cp "$repo/web/parity/tape.hirsel" "$ws/tape_wasm/"
cp "$repo/web/parity/wasm.hdata" "$ws/tape_wasm/hirsel.hdata"
cp "$repo/web/parity/tape.hirsel" "$repo/web/parity/main.hirsel" "$ws/tape_native/"
cp "$repo/web/parity/native.hdata" "$ws/tape_native/hirsel.hdata"
{
    printf 'pkg_v1.Workspace(\n    members: ["tape_wasm", "tape_native"],\n    root_package: Some(Package(\n'
    sed '1d;$s/)$/)),/' "$repo/sound/hirsel.hdata"
    printf ')\n'
} > "$ws/hirsel.hdata"
echo "$ws"
