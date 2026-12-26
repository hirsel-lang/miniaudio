# PipeWire audio for Linux

`hirsel.ai/pipewire@1` connects to the native registry socket and uses the toolchain's System provider for PCM registration on Linux. The [root package](../README.md) shares the [live adapter](live.hirsel). Opening a Device alone performs no audio I/O.

## List and select devices

Use Git directory `pipewire` and authority `[Net, Foreign]` for live I/O. Grant the application `Clock`, `--grant "Net=UnixRoot pw $XDG_RUNTIME_DIR;UnixConnect pw pipewire-0"` and `--grant Foreign=hirsel.ai/pipewire@1/pipewire/StreamService`. Discovery alone needs only Net authority in the dependency. Pass the root label and socket basename to `inventory` or `inventory_if_present`; the registry and native service must connect to the same daemon.

```hirsel
let until = At(clock, host.mono_ns(clock) + 3000000000)
let devices = pipewire.inventory_if_present(n, "pw", "pipewire-0", until)?
let mut out = pipewire.open_device_on(Playback, SystemDefault, 8192)?
let primed = pipewire.push_playback(mut out, first_block)?
let mut live = pipewire.open_live(service, take out, devices)?
let state = pipewire.service_live(mut live)?
```

`inventory` finishes a registry sync and, when available, a second sync after binding the default metadata object. The socket halves drop on return. Both `playback` and `capture` report the total and up to 64 selectable nodes. A zero rate or channel count means the registry did not advertise it. Pass `Id(string.from(node.id))` to select by node name in the chosen direction. Explicit picks use the current object serial when advertised and disable fallback. Without default metadata, `SystemDefault` leaves routing to the session manager.

Call `service_live` on each owner turn until the stream reaches `Running`.
`push_live`, `pull_live` and `live_stats_into` also service events. Supply
exactly 40 bytes to the stats call. Use `reopen_live(mut live, fresh_devices)`
to reconnect. After `stop_live(mut live)?`, either call `close_live(take live)`
or recover the stopped device with `reclaim_live(take live)?`.

## Stream service boundary

One owner task serializes control and ordinary transfers per direction. PCM is interleaved F32LE at 48 kHz. Counts are frames, with eight bytes per stereo playback frame and four per mono capture frame. Overflow drops the newest suffix. Playback underruns emit silence. Capture only writes the returned prefix.

The package-local [owner](stream.hirsel) consumes a stopped device. It encodes each connection property as two length-prefixed UTF-8 strings following the entry count. All lengths and the count are little-endian u32. It transfers any primed playback exactly once into the registration before connecting. Subsequent push, pull and stats calls go to that registration. The 40-byte snapshot contains five little-endian u64 values in order of playback overruns, playback underruns, capture overruns, capture underruns and callback frames. Pre-handover losses are added to each absolute snapshot once.

The native service revokes process permission on transitions and reports each event in FIFO order. Each five-word header carries epoch, sequence, tag, value and complete POD length. Within an epoch the first sequence is arbitrary and each following event advances by one without wrapping. A short read (`-3`) leaves the POD untouched. Retry `NeedPod(n)` with at least `n` bytes. The retry must match all five header words. Queue overflow (`-4`) latches `Lost`.

The owner acknowledges only the latest decision after the queue empties. If a transition overtakes that decision (`+2`), the owner keeps processing disabled and drains again within the remaining budget. On `More`, resume on the next owner turn. Only an accepted decision for state 3 and a validated format enables processing. A negative acknowledgement, skipped sequence, invalid format, disconnect or selected removal latches `Lost`.

Stats status 0 and 1 both deliver a complete snapshot. Status 1 latches `Lost` and leaves the final counters readable until stop. A negative status invalidates all counters. A successful stats read alone never enables processing.

**No Hirsel code runs on the real-time thread.** The generated native callback alone touches the OS buffers and preallocated native PCM storage. It must requeue each dequeued buffer exactly once, including rejected buffers. It cannot touch a Hirsel value or call-scoped loan. `process_capture` and `process_playback` are virtual references only.

The live adapter keeps the grant and its handle in one registration resource. A failed stop retains the registration for retry. Native release must prevent further callbacks and drain active callbacks before freeing storage, including on setup failure and cancellation.

## Focused checks

The owner law needs no host grants. It compares all 125 three-event histories against a separate readiness model and exercises races across drain budgets, short reads, loss snapshots, handover and stop with a deterministic service trace.

```sh
hirsel test . --all --exact hirsel.ai/pipewire@1/tests/stream_owner
```

In this directory run an isolated stock PipeWire daemon in one terminal. The test configuration loads only virtual audio nodes.

```sh
mkdir -m 700 /tmp/hirsel-pipewire-law
PIPEWIRE_RUNTIME_DIR=/tmp/hirsel-pipewire-law pipewire -c "$PWD/virtual.conf"
```

In a second terminal run the grouped test.

```sh
hirsel test . --all --exact hirsel.ai/pipewire@1/tests/virtual_loopback --grant Clock --grant Net
```

This second check reads the real registry and defaults and exercises the virtual process functions in memory. The owner law also covers the 264-byte PipeWire 1.6.2 format, mixed plain and fixed Choice(None) properties, repeated identical values and malformed alternatives for both stream directions.

For native playback, use a private mount namespace or an isolated host. In the test namespace expose the same daemon at `/run/pipewire/pipewire-0` and `/tmp/hirsel-pipewire-law/pipewire-law`. The test runner clears the environment, so setting `PIPEWIRE_REMOTE` alone only affects the routing tools. Never replace a desktop socket.

```sh
hirsel test . --all --exact hirsel.ai/pipewire@1/tests/live_playback --grant Clock --grant Net --grant Foreign=hirsel.ai/pipewire@1/pipewire/StreamService
```

The isolated graph has no session manager. In another terminal set `PIPEWIRE_RUNTIME_DIR=/tmp/hirsel-pipewire-law` and `PIPEWIRE_REMOTE=pipewire-law` for the routing tools. When the test stream appears in `pw-cli ls Node`, configure its output and connect both channels within 12 seconds. Use the stream node ID for `$id` and the output port prefix from `pw-link -o` for `$name`.

```sh
pw-cli set-param "$id" PortConfig '{ direction: Output, mode: dsp, monitor: false, format: { mediaType: audio, mediaSubtype: raw, format: F32LE, rate: 48000, channels: 2, position: [ FL, FR ] } }'
pw-link "$name:output_FL" law.out:playback_FL
pw-link "$name:output_FR" law.out:playback_FR
```

The law requires callbacks to consume primed silence, submits a second block, stops the stream, reclaims the device and closes it. It opens no input. Stop the private daemon and remove its runtime directory when done.
