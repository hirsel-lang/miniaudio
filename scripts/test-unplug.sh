#!/bin/bash
# Runs law_virtual_named_unplug on a private PipeWire graph: opens the test
# sink and source, waits until the law's streams are linked to them and carry
# frames, then removes both nodes under the running streams. Needs pipewire, wireplumber,
# pw-cli, pw-link and dbus-run-session. Tests run with an empty environment, so
# the graph listens in libpipewire's system directory, /run/pipewire: create it,
# owned by the current user, on a machine where no other server uses it.
set -euo pipefail
if [[ ${1:-} != --discovery && -z ${MINIAUDIO_PRIVATE_BUS:-} ]]; then
    MINIAUDIO_PRIVATE_BUS=1 exec dbus-run-session -- "$0" "$@"
fi
repo=$(cd "$(dirname "$0")/.." && pwd)
compiler=${HIRSEL:-hirsel}
work=$(mktemp -d "${TMPDIR:-/tmp}/miniaudio-unplug.XXXXXX")
export XDG_RUNTIME_DIR=$work PIPEWIRE_RUNTIME_DIR=/run/pipewire XDG_STATE_HOME=$work XDG_CONFIG_HOME=$work
pids=()
cleanup() {
    for pid in "${pids[@]}"; do
        case $(ps -o comm= -p "$pid") in
            pipewire|wireplumber|hirsel) kill "$pid" 2>/dev/null || true ;;
        esac
    done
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

if [[ ${1:-} == --discovery ]]; then
    probe=${2:?pass a prebuilt discovery executable}
    unset PIPEWIRE_RUNTIME_DIR PIPEWIRE_REMOTE XDG_RUNTIME_DIR
    for graph in A B; do
        dir="$work/$graph"
        mkdir -m 700 "$dir"
        mkfifo "$dir/ready"
        sed -e 's/core.name = pipewire-law/core.name = pipewire-0/' \
            -e "s/law[.]/$graph./g" "$repo/pipewire/virtual.conf" > "$dir/graph.conf"
        printf 'context.exec = [ { path = "/usr/bin/tee" args = "%s/ready" } ]\n' "$dir" >> "$dir/graph.conf"
        XDG_RUNTIME_DIR="$dir" env -u PIPEWIRE_CONFIG_DIR pipewire -c "$dir/graph.conf" \
            </dev/null > "$work/$graph.log" 2>&1 &
        pids+=("$!")
        timeout 5 head -c 1 "$dir/ready" || fail "starting graph $graph"
    done
    check_discovery() {
        local label=$1 expected=$2 actual status=0
        shift 2
        actual=$(timeout 8 env "$@" "$probe") || status=$?
        printf '%s exit=%s %s\n' "$label" "$status" "$actual"
        [[ $status == 0 && $actual == "$expected" ]] || fail "$label discovery"
    }
    check_discovery A $'out A.out true\nin A.in true' XDG_RUNTIME_DIR="$work/A"
    check_discovery B $'out B.out true\nin B.in true' XDG_RUNTIME_DIR="$work/B"
    check_discovery override $'out B.out true\nin B.in true' XDG_RUNTIME_DIR="$work/A" PIPEWIRE_REMOTE="$work/B/pipewire-0"
    check_discovery unset null
    check_discovery nonexistent null XDG_RUNTIME_DIR="$work/missing"
    check_discovery absent null XDG_RUNTIME_DIR="$work"
    exit 0
fi

[[ -w /run/pipewire ]] || fail "/run/pipewire is not a writable directory"
[[ ! -e /run/pipewire/pipewire-0 ]] || fail "another PipeWire server uses /run/pipewire"
pipewire > "$work/pipewire.log" 2>&1 &
pids+=($!)
until_true "PipeWire did not start" test -S /run/pipewire/pipewire-0
wireplumber > "$work/wireplumber.log" 2>&1 &
pids+=($!)

node() {
    pw-cli create-node adapter "{ factory.name=support.null-audio-sink node.name=$1 media.class=$2 priority.session=$3 ${4:-} audio.position=[ FL FR ] object.linger=true }" >> "$work/nodes.log" 2>&1
}
node hma-default-sink Audio/Sink 2000
node hma-test-sink Audio/Sink 100
node hma-default-source Audio/Source/Virtual 2000
# A virtual source has no upstream driver for WirePlumber to activate. Make the
# selected source a driver so its capture callbacks advance during the law.
node hma-test-source Audio/Source/Virtual 100 node.driver=true
defaults_ready() {
    local metadata
    metadata=$(pw-metadata 0 2>/dev/null) || return 1
    [[ $metadata == *"'default.audio.sink' value:'{\"name\":\"hma-default-sink\"}'"* &&
        $metadata == *"'default.audio.source' value:'{\"name\":\"hma-default-source\"}'"* ]]
}
until_true "the default devices were not selected" defaults_ready

"$compiler" test "$repo" --all --locked --test-timeout 60 \
    --exact hirsel.ai/miniaudio@1/tests/law_virtual_named_unplug \
    --grant Clock --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio > "$work/law.log" 2>&1 &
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
# The law links a second stream to the sink once both devices have carried frames.
both_flowing() {
    links=$(pw-link --links 2>/dev/null) || return 1
    [[ $(grep -c -- '|-> hma-test-sink:playback_FL' <<< "$links") -ge 2 ]] && return 0
    kill -0 "$law" 2>/dev/null || fail "the law ended before its streams carried frames"
    return 1
}
until_true "the streams carried no frames" both_flowing
pw-cli destroy hma-test-sink >> "$work/nodes.log" 2>&1
pw-cli destroy hma-test-source >> "$work/nodes.log" 2>&1
wait "$law" || fail "the law did not pass"
grep '^pass ' "$work/law.log" || fail "the law did not run"
echo "PASS both streams lost their devices"
