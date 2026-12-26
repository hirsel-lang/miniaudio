# PipeWire audio for Linux

`hirsel.ai/pipewire@1` uses only the Hirsel toolchain. The registry client connects directly to a native PipeWire socket. The package prepares the stream arguments and implements the owner protocol. Live playback and capture still require the toolchain's System provider and native PCM registration. Opening a Device alone performs no audio I/O.

## List and select devices

Grant Net access to the native socket with `--grant "Net=UnixRoot pw $XDG_RUNTIME_DIR;UnixConnect pw pipewire-0"` and supply a clock for the deadline. The dependency uses Git directory `pipewire` and authority `[Net]`.

```hirsel
let until = At(clock, host.mono_ns(clock) + 3000000000)
let devices = pipewire.inventory(n, "pw", "pipewire-0", until)?
let mut mic = pipewire.open_device_on(Capture, SystemDefault, 9600)?
let input = pipewire.start_device(mut mic, devices)?
```

`inventory` finishes a registry sync and, when available, a second sync after binding the default metadata object. The socket halves drop on return. Both `playback` and `capture` report the total and up to 64 selectable nodes. A zero rate or channel count means the registry did not advertise it. Pass `Id(string.from(node.id))` to select by node name in the chosen direction. Explicit picks use the current object serial when advertised and disable fallback. Without default metadata, `SystemDefault` leaves routing to the session manager.

## Stream service boundary

One owner task serializes control and ordinary transfers per direction. PCM is interleaved F32LE at 48 kHz. Counts are frames, with eight bytes per stereo playback frame and four per mono capture frame. Overflow drops the newest suffix. Playback underruns emit silence. Capture only writes the returned prefix.

The package-local [owner](stream.hirsel) consumes a stopped device. It encodes each connection property as two length-prefixed UTF-8 strings following the entry count. All lengths and the count are little-endian u32. It transfers any primed playback exactly once into the registration before connecting. Subsequent push, pull and stats calls go to that registration. The 40-byte snapshot contains five little-endian u64 values in order of playback overruns, playback underruns, capture overruns, capture underruns and callback frames. Pre-handover losses are added to each absolute snapshot once.

The native service must revoke process permission on transitions and report each event in FIFO order. Each five-word header carries epoch, sequence, tag, value and complete POD length. A short span must report the required length, retain the event and leave the payload untouched. The owner requests more space and checks the retried identity. It handles signed stream states, format changes and global removals. After reaching an empty queue it acknowledges only the latest epoch and sequence. Only state 3 with a validated format can enable processing. A missing sequence, lost event, rejected acknowledgement, invalid format, disconnect or selected removal latches `Lost`.

**No Hirsel code runs on the real-time thread.** The generated native callback alone touches the OS buffers and preallocated native PCM storage. It must requeue each dequeued buffer exactly once, including rejected buffers. It cannot touch a Hirsel value or call-scoped loan. `process_capture` and `process_playback` are virtual references only.

The future `Foreign[pipewire.StreamService]` grant and its handle belong in one registration resource. A failed stop retains the registration for retry. The native release must establish quiescence and prevent future callback entry before freeing storage, including on setup failure and cancellation. Only after a successful stop may the owner reclaim the device and reconnect using fresh inventory and a new epoch.

## Focused checks

The owner law needs no host grants. It compares all 125 three-event histories against a separate readiness model and exercises handover, loss, retry and stop with a deterministic service trace.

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

Stop the daemon and remove its empty runtime directory. This second check reads the real registry and defaults, verifies fixed SPA bytes and exercises the virtual process functions in memory against independent sample queues. Neither check establishes live streaming. A live test still needs a routed, driven graph with actual native dequeues, known PCM, requeues and teardown.
