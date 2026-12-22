#!/usr/bin/env bash
# Run from a comparison directory with the two binaries and the observer.
set -euo pipefail
export LC_ALL=C
uname -sm
head -1 /proc/loadavg
ps -eo comm,%cpu,psr --sort=-%cpu | head -10 || true
taskset -cp "$$"
./probe ref.pcm >probe.log
./synth tape >port.pcm
python3 - <<'PY'
from pathlib import Path
import hashlib, struct
expected = 'bff7875b3eed02d708afe041b90ebc8b86f1eb16f9e4939a92448cb959332f71'
ref, port = (Path(s+'.pcm').read_bytes() for s in ('ref', 'port'))
stride = 8 + 240 * 8
if len(ref) != len(port) or len(ref) != 1200 * stride:
    raise SystemExit(f'expected 1200 bursts, got {len(ref)} and {len(port)} bytes')
for i in range(1200):
    a, b = [v[i*stride:(i+1)*stride] for v in (ref, port)]
    if a[:8] != b[:8]:
        raise SystemExit(f'first schedule difference at burst {i}')
    if a != b:
        j = next(j for j in range(480) if a[8+j*4:12+j*4] != b[8+j*4:12+j*4])
        values = [struct.unpack_from('<f', v, 8+j*4)[0] for v in (a, b)]
        raise SystemExit(f'first PCM difference at frame {240*i+j//2} channel {j%2}: {values}')
if hashlib.sha256(ref).hexdigest() != expected:
    raise SystemExit('reference changed')
print('1200 schedules and 288000 stereo frames equal', expected)
PY
failed=0
for mode in voice latency jitter utilization; do
    opts=(-a0 -f0 -d0 -b240 -B2 -r48000 -s6 -n8 -p50)
    case "$mode" in
        voice) key=VoiceMark_50 ;;
        latency) key=audio.latency.frames; opts+=(-N16 -ms) ;;
        jitter) key=JitterMark; opts+=(-N16 -ms) ;;
        utilization) key=UtilizationMark ;;
    esac
    ./reference/synthmark.app "-t${mode:0:1}" "${opts[@]}" >"stock-$mode.log" 2>&1 || failed=1
    ./synth "$mode" >"port-$mode.log" 2>&1 || failed=1
    for side in stock port; do
        printf '%s %s ' "$side" "$mode"
        grep -E "^${key//./\\.} += +[0-9]" "$side-$mode.log" || { tail -5 "$side-$mode.log"; failed=1; }
    done
done
head -1 /proc/loadavg
exit "$failed"
