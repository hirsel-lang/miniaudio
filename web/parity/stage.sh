#!/bin/sh
# Stage a scratch workspace holding the package plus the two tape members, so the
# repository manifest and published root stay unchanged. Prints the workspace path.
set -eu
repo=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
ws=${1:?usage: stage.sh <scratch-dir>}
rm -rf "$ws"
mkdir -p "$ws/tape_wasm" "$ws/tape_native"
cp "$repo"/*.hirsel "$ws/"
cp -R "$repo/native" "$ws/native"
cp "$repo/web/parity/tape.hirsel" "$ws/tape_wasm/"
cp "$repo/web/parity/wasm.hdata" "$ws/tape_wasm/hirsel.hdata"
cp "$repo/web/parity/tape.hirsel" "$repo/web/parity/main.hirsel" "$ws/tape_native/"
cp "$repo/web/parity/native.hdata" "$ws/tape_native/hirsel.hdata"
python3 - "$repo/hirsel.hdata" "$ws/hirsel.hdata" <<'PY'
import sys
s = open(sys.argv[1]).read().rstrip()
assert s.startswith('pkg_v1.Package(\n') and s.endswith(')')
body = s[len('pkg_v1.Package(\n'):-1]
open(sys.argv[2], 'w').write('pkg_v1.Workspace(\n    members: ["tape_wasm", "tape_native"],\n'
    '    root_package: Some(Package(\n' + body + ')),\n)\n')
PY
echo "$ws"
