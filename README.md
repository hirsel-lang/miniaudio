# hirsel.ai/miniaudio

Native 48 kHz playback and capture. The mixer, spatial types and DSP functions
now live in [hirsel.ai/sound](sound/README.md). Use the sound package for
rendering and the miniaudio package for device I/O. Both accept interleaved
little-endian f32 PCM.
See the [prepared graph example](sound/README.md#prepared-stereo-graphs), [native playback task](sound_output/README.md) and [SynthMark suite](synthmark/README.md).

## Device I/O

The root package uses the Hirsel **System** provider on x86-64 Linux
(PipeWire 0.3.65+) and Apple Silicon macOS (CoreAudio and CoreFoundation).
It contains no native archive. Use a toolchain with System foreign linking.
The [PipeWire](pipewire/README.md) and [HAL](coreaudio/README.md) workspace
members also expose the live services independently, each with its own
Foreign grant. Their virtual protocols and injected owner tests need no
native registration.

Use dependency authority `[Clock, Foreign, Net]` and grant `Clock` and
`Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio`. Linux discovery also needs a
caller-selected Unix root and socket, for example
`--grant "Net=UnixRoot pw $XDG_RUNTIME_DIR;UnixConnect pw pipewire-0"`.
The socket must address the same server as the host PipeWire service.
Use `miniaudio.discover(audio, clock, net, "pw", "pipewire-0")?` on Linux. For macOS or timed
null I/O use `miniaudio.Context(audio: audio, clock: clock, registry: None)`.
If the selected socket is absent, discovery returns a context with no host
audio and the null path remains usable. Denied access, malformed registry data
and backend failures still return `Error`.

The current System catalog exposes PipeWire PCM registration symbols only. It
does not expose `pw_context`, `pw_core` or registry enumeration bindings, so a
Linux process cannot derive `XDG_RUNTIME_DIR` inside the native service yet.
The grouped unplug law therefore keeps a `/run/pipewire` root for its isolated
daemon. Applications should bind their own runtime directory and pass its root
label to `discover`.

```hirsel
let ctx = miniaudio.discover(audio, clock, net, "pw", "pipewire-0")?
let endpoints = miniaudio.list_playback_devices(ctx, 64)?
let mut out = miniaudio.open_device(ctx, Playback, 2, 8192, false)?
let primed = miniaudio.push_playback(mut out, first_block)?
miniaudio.start_device(mut out)?
let stats = miniaudio.device_stats(mut out)?
miniaudio.stop_device(mut out)?
miniaudio.close_device(take out)
```

Discovery takes a bounded snapshot. `backend_availability`,
`list_playback_devices` and `list_capture_devices` use that snapshot on
Linux and query HAL on macOS. Lists contain at most 64 selectable endpoints.
To select a named endpoint, pass `Id(string.from(info.id))` after the mode
in `open_device_on`. A missing or wrong-direction ID gives `Unknown(-6)`
at start. A named stream never falls back to the default.

Live playback uses two channels and capture uses one. Use separate devices
for independent routes, or `Duplex` with two playback channels and the
default mono input. Only starting a device with input enables capture.
A ring holds 64 through 480,000 frames on Linux or 65,536 on macOS. Playback
can be primed while stopped. Push and pull return frames. Excess input is
dropped at the tail, playback underruns produce silence, and only the
returned capture prefix is valid.

Keep a device on one owner task. `device_state(mut dev)`, transfers and
`device_stats_into(mut dev, mut scratch)` service the PipeWire event queue.
Use `refresh_device(mut dev)` on HAL route notifications to check for
removal or changed settings. The 40-byte stats buffer holds little-endian
u64 playback overruns, playback underruns, capture overruns, capture
underruns and callback frames. Duplex uses the playback clock. A lost
registration refuses transfers. Call `reopen_device(mut dev, fresh_ctx)`
with fresh discovery to retry the same route. Stop failure retains ownership
for retry. Close consumes the device. Native services quiesce callbacks
before freeing their per-direction lock-free SPSC rings. No audio callback
enters Hirsel or retains call-scoped buffers.

For headless use, pass `true` for the final argument to `open_device`.
The null device accounts for elapsed 256-frame periods on the owner task
using the monotonic clock. It retains consumed playback for
`pull_null_consumed`, supplies silent input, and freezes counters at stop.

## Focused checks

```sh
hirsel test . --all --exact hirsel.ai/miniaudio@1/tests/law_starved_and_flooded_frames_are_counted --grant Clock --grant Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio
```

The grouped `law_live_output_reopen` needs a Mac with a real output.
It submits silence and requires the device clock to advance across two
registrations. It never requests input. On Linux, `scripts/test-unplug.sh`
starts a dedicated graph with only test endpoints, verifies both links,
then removes the selected sink and source. Run it only on a host with
a dedicated writable `/run/pipewire` and no existing server there.

## HRTF data

Bill Gardner and Keith Martin, *HRTF Measurements of a KEMAR Dummy-Head Microphone*,
MIT Media Lab, May 1994. The table in `sound/kemar.hirsel` comes from
[compact.tar.Z](https://sound.media.mit.edu/resources/KEMAR/compact.tar.Z).
The measurement license is in `vendor/kemar/LICENSE`; see `NOTICES.md` for
third-party notices.

## Browser

The mixer and spatializer are plain Hirsel with no native calls, so a package
that uses only them builds for `wasm32-unknown-unknown` as a compute module
with no imports. `web/parity/run.sh` checks that build. It renders a 48-block
tape (960-frame stereo blocks, eight voices covering every attenuation model,
gain smoothing, occlusion, HRTF switching, deactivation, voice reset, reverb
changes and Doppler pitch) as a compute module in Chrome and as a native
program, and requires the two outputs to be byte-identical. The tape depends on sound with empty authority.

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
