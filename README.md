# hirsel.ai/miniaudio

Deterministic 48 kHz stereo spatial mixing, MIT KEMAR HRTF, a Butterworth occlusion
filter, and Schroeder reverb. The mixer and HRTF lookup are pure Hirsel and take no
capability grant. PCM buffers use little-endian interleaved f32 samples. The spatial
mixer exposes a Doppler pitch ratio for callers that resample voice input.

## Device I/O

The native device API supports mono and stereo playback, capture, and duplex I/O.
Call `backend_availability` to inspect the compiled host backend (`PipeWire` or
`CoreAudio`), whether it is currently reachable with audio endpoints, and the
deterministic `Null` fallback. Call `enumerate_devices` (or `list_playback_devices`
/ `list_capture_devices`) for bounded endpoint metadata up to `MAX_DEVICES` (64).
Pass an audio grant to `open_device` for the system default, or pass
`SystemDefault` or `Id(info.id)` to `open_device_on` after the mode. Both calls
allocate the rings. Only `start_device` contacts PipeWire or CoreAudio. Use an
ID from the matching direction. Playback and capture accept a single ID.
Duplex and the timed null backend require `SystemDefault`. Empty IDs, embedded
NUL bytes and IDs longer than 128 UTF-8 bytes return `BadArg`.

A missing ID or wrong direction at start returns `Unknown(-6)`. A backend that
cannot connect or establish the requested route returns `BackendError`.
A failed start leaves the device `Stopped`. A named stream never falls back
to the default. If its endpoint or link disappears, `device_state(dev)`
changes from `Running` to `Lost` and PCM transfers and repeated starts return
`InvalidState`. Call `stop_device` to clear the loss and discard buffered PCM,
then start again to resolve the same ID. Close and reopen to change targets.

Each callback only reads or writes archive-owned PCM rings and atomic counters. The
null backend starts a pthread. PipeWire owns the stream callbacks on its thread
loop, and AudioToolbox owns the AudioQueue callbacks. Stop and close join the null
worker, or stop and dispose the host streams before their ring memory is freed.
Device startup, stop, and close may wait.

Linux images that reach the device API link `libpipewire-0.3.so.0` (0.3.65 or later).
The DSP alone needs no system audio library.

## Build and test

Rebuild the Linux archive with the pinned Hirsel LLVM and PipeWire development headers.

```sh
LLVM_SYS_231_PREFIX=/path/to/llvm ./build.sh
```

Rebuild the Darwin archive with Hirsel's Darwin foreign kit and a local macOS SDK.

```sh
DARWIN_SDKROOT=/path/to/MacOSX.sdk ./build.sh --darwin /path/to/darwin-foreign /path/to/scratch
```

Update the rebuilt archive's SHA-256 in `hirsel.hdata`, then run the package gates.

```sh
hirsel fmt --check .
hirsel check . --frozen
hirsel audit . --frozen
HIRSEL_JOBS=2 hirsel test . --locked --rerun --backend cranelift,llvm \
  --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio
hirsel pack . --frozen -o miniaudio.hpkg
```

The unplug law runs its device checks only on a private PipeWire graph with
exactly two sinks and two sources. Use non-lingering virtual adapters named
`hma-default-sink` and `hma-default-source` as defaults, plus `hma-test-sink`
and `hma-test-source`. Run one backend at a time with a fresh graph. The graph
owner must observe both links to the test nodes, disconnect their owners while
the streams are active, and reject any link to either default. A headless
pass alone provides no evidence of unplug handling.

## HRTF data

Bill Gardner and Keith Martin, *HRTF Measurements of a KEMAR Dummy-Head Microphone*,
MIT Media Lab, May 1994. The table in `kemar.hirsel` comes from
[compact.tar.Z](https://sound.media.mit.edu/resources/KEMAR/compact.tar.Z).
Regenerate it with `python3 scripts/gen_kemar_table.py compact kemar.hirsel`.
The measurement license is in `vendor/kemar/LICENSE`; see `NOTICES.md` for
third-party notices.

## Browser

The mixer and spatializer are plain Hirsel with no native calls, so a package
that uses only them builds for `wasm32-unknown-unknown` as a compute module
with no imports. `web/parity/run.sh` checks that build. It renders a 48-block
tape (960-frame stereo blocks, eight voices covering every attenuation model,
gain smoothing, occlusion, HRTF switching, deactivation, voice reset, reverb
changes and Doppler pitch) as a compute module in Chrome and as a native
program, and requires the two outputs to be byte-identical. A package that
depends on miniaudio still declares `authority: [Foreign]`, even when it never
opens a device.

### Browser device

`web/device.js` (with `web/worklet.js`) is the device target for browsers.
`openDevice({ mode, channels, ringFrames })` takes the native arguments and
refuses with the same `BadArg`. A device has `start`, `stop`, `close`,
`pushPlayback`, `pullCapture` and `stats` with native units and semantics.
`pushPlayback` accepts up to the free ring and counts the rest as playback
overruns. A starved device plays silence and counts underrun frames. A short
pull counts capture underruns. `callback_frames_total` counts device frames.
Calls after `close` are `InvalidState`. Errors are `DeviceError`s with the
miniaudio names.

- **Transport.** The AudioContext runs at 48 kHz, so the browser resamples
  only at the device boundary. Accepted frames go to the worklet in
  transferable blocks from a fixed pool, over the node's MessagePort, with no
  SharedArrayBuffer. Queued frames never exceed `ringFrames`. The worklet
  drains 128-frame quanta without allocating and sends each drained block back
  with the counters.
- **Borrowing blocks.** `borrowPlayback()` lends a pooled block to fill in
  place (an Opus decode, for example). `submitPlayback(block, frames)` queues
  it under the same capacity rule and gives the block back to the pool.
- **Browser-owned state.** The browser owns permission, latency and lifetime,
  and the device reports them:
  - `state` is `running`, `suspended` (started, but autoplay policy or an
    interruption holds the context; the next pointer or key gesture resumes
    it, and an `autoplay` event fires), `stopped` or `closed`.
  - Only Capture and Duplex devices ask for the microphone, with echo
    cancellation, noise suppression and gain control off. A denied Capture
    open fails with `PermissionDenied`. A denied Duplex device keeps playing,
    with `captureState` `denied`.
  - `capturechange` reports a track that ended or was muted.
  - `devicechange` reports input or output device changes.
  - `latency()` returns the context's base and output latency.

`web/test/run.sh` plays the mixer tape from the compute build through the
device in headless Chrome and requires the recorded output to equal the native
tape byte for byte. It also checks:
- the refill bound with zero overruns;
- `frames - underruns == accepted`;
- underrun silence and counts;
- borrow/submit;
- the exact `ring_frames` bound on a stopped device;
- capture of a 750 Hz fake microphone tone;
- refused permission, autoplay suspension and resume on a gesture, and close.
