#!/bin/bash
# Runs law_virtual_named_unplug on a private PipeWire graph: opens the test
# sink and source, waits until the law's streams are linked to them, then
# removes both nodes under the running streams. Needs pipewire, wireplumber,
# pw-cli, pw-link and dbus-run-session. Tests run with an empty environment, so
# the graph listens in libpipewire's system directory, /run/pipewire: create it,
# owned by the current user, on a machine where no other server uses it.
set -euo pipefail
if [[ -z ${MINIAUDIO_PRIVATE_BUS:-} ]]; then
    MINIAUDIO_PRIVATE_BUS=1 exec dbus-run-session -- "$0" "$@"
fi
repo=$(cd "$(dirname "$0")/.." && pwd)
compiler=${HIRSEL:-hirsel}
work=$(mktemp -d "${TMPDIR:-/tmp}/miniaudio-unplug.XXXXXX")
export XDG_RUNTIME_DIR=$work PIPEWIRE_RUNTIME_DIR=/run/pipewire XDG_STATE_HOME=$work XDG_CONFIG_HOME=$work
pids=()
cleanup() {
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    wait || true
    rm -rf "$work"
}
trap cleanup EXIT
fail() {
    echo "FAIL: $1" >&2
    tail -n 20 "$work"/*.log >&2 || true
    exit 1
}
# until_true WHAT COMMAND...: polls for at most ten seconds.
until_true() {
    local what=$1
    shift
    for _ in $(seq 200); do
        if "$@"; then return; fi
        sleep 0.05
    done
    fail "$what"
}

[[ -w /run/pipewire ]] || fail "/run/pipewire is not a writable directory"
[[ ! -e /run/pipewire/pipewire-0 ]] || fail "another PipeWire server uses /run/pipewire"
pipewire > "$work/pipewire.log" 2>&1 &
pids+=($!)
until_true "PipeWire did not start" test -S /run/pipewire/pipewire-0
wireplumber > "$work/wireplumber.log" 2>&1 &
pids+=($!)

node() {
    pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1 media.class=$2 priority.session=$3 audio.position=[ FL FR ] object.linger=true }" >> "$work/nodes.log" 2>&1
}
node hma-default-sink Audio/Sink 2000
node hma-test-sink Audio/Sink 100
node hma-default-source Audio/Source/Virtual 2000
node hma-test-source Audio/Source/Virtual 100
defaults_ready() {
    local metadata
    metadata=$(pw-metadata 0 2>/dev/null) || return 1
    [[ $metadata == *"'default.audio.sink' value:'{\"name\":\"hma-default-sink\"}'"* &&
        $metadata == *"'default.audio.source' value:'{\"name\":\"hma-default-source\"}'"* ]]
}
until_true "the default devices were not selected" defaults_ready

"$compiler" test "$repo" --all --locked --test-timeout 60 \
    --exact hirsel.ai/miniaudio@1/tests/law_virtual_named_unplug \
    --grant Clock --grant Net --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio > "$work/law.log" 2>&1 &
law=$!
pids+=("$law")
links=
both_linked() {
    links=$(pw-link --links 2>/dev/null) || return 1
    [[ $links == *hma-test-sink:playback_* && $links == *hma-test-source:capture_* ]] && return 0
    kill -0 "$law" 2>/dev/null || fail "the law ended before its streams were linked"
    return 1
}
until_true "the streams were not linked to the test devices" both_linked
[[ $links != *hma-default-* ]] || fail "a stream was linked to a default device"
sleep 0.5
pw-cli destroy hma-test-sink >> "$work/nodes.log" 2>&1
pw-cli destroy hma-test-source >> "$work/nodes.log" 2>&1
wait "$law" || fail "the law did not pass"
grep '^pass ' "$work/law.log" || fail "the law did not run"
echo "PASS both streams lost their devices"
