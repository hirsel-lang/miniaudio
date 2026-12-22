#!/bin/sh
# Mixer parity: builds the tape as a wasm32 compute module and as a native
# program from the same sound sources, runs both, and requires Chrome's
# blocks to equal the native blocks byte for byte. Needs node >= 22 and $CHROME.
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
compiler=${HIRSEL:-hirsel}
work=$(mktemp -d "${TMPDIR:-/tmp}/miniaudio-parity.XXXXXX")
trap 'rm -rf "$work"' EXIT
ws=$("$here/stage.sh" "$work/ws")
cd "$ws"
"$compiler" lock . >/dev/null
"$compiler" build tape_wasm --target wasm32-unknown-unknown -o "$work/tape.wasm"
mkdir -p "$work/out"
"$compiler" build tape_native --frozen -o "$work/tape"
(cd "$work/out" && "$work/tape")
node "$here/run.mjs" "$work/tape.wasm" "$work/out/tape.native"
