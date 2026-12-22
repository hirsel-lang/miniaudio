#!/bin/sh
# Browser device e2e: builds the mixer tape as a wasm32 compute module and as a
# native program, then plays the compute output through web/device.js in
# headless Chrome and checks it against the native tape, along with refill
# bounds, underrun, borrow/submit, capture from a fake tone microphone, refused
# permission, autoplay suspension and close. Needs node >= 22 and $CHROME.
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
compiler=${HIRSEL:-hirsel}
work=$(mktemp -d "${TMPDIR:-/tmp}/miniaudio-device.XXXXXX")
trap 'rm -rf "$work"' EXIT
ws=$("$here/../parity/stage.sh" "$work/ws")
cd "$ws"
"$compiler" lock . >/dev/null
mkdir -p "$work/art" "$work/out"
"$compiler" build tape_wasm --target wasm32-unknown-unknown -o "$work/art/tape.wasm"
"$compiler" build tape_native --frozen -o "$work/tape"
(cd "$work/out" && "$work/tape")
node "$here/device.mjs" "$work/art/tape.wasm" "$work/out/tape.native"
