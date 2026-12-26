# PipeWire audio for Linux

`hirsel.ai/pipewire@1` uses only the Hirsel toolchain. The registry client connects directly to a native PipeWire socket. The streaming API prepares the arguments for libpipewire and processes borrowed SPA buffers. Actual stream creation, callback dispatch and mapped-buffer loans still need the host service ABI. Opening a Device alone performs no audio I/O.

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

Use one serialized owner per Device. PCM is interleaved F32LE at 48 kHz. Queue sizes, counts and loss counters are frames. Prime stereo playback with `push_playback` before starting. Overflow accepts the oldest prefix and drops the remainder. Playback underflow emits silence. Mono `pull_capture` only writes the returned prefix. The process functions, application transfers and stats snapshots are `noalloc`.

The runtime needs these operations on `libpipewire-0.3.so.0`.

1. Own a loop, context, core and listeners. Construct stream properties from `Connection.properties`. Call `pw_stream_new`, `pw_stream_add_listener` and `pw_stream_connect` with the supplied direction, target ID, flags and a one-element parameter array pointing at the aligned `param` POD.
2. Keep the connection epoch with the listener. Route state changes to `stream_state`, core errors to state -1, selected node removals to `global_removed`, and SPA_PARAM_Format changes to `format_changed` with the complete negotiated POD or an empty slice on removal.
3. On process, call `pw_stream_dequeue_buffer`. Require one mapped plane with a non-null data pointer and chunk. Lend exactly `spa_data.maxsize` bytes and the 16-byte `spa_chunk` for this call only. Call `process_capture` for input or `process_playback` with `pw_buffer.requested` for output. Set output `pw_buffer.size` to the returned frame count, zero on error. Always call `pw_stream_queue_buffer` once for a dequeued buffer, including on rejected buffers. No callback may race application access or retain a loan.
4. Quiesce callbacks, remove listeners, disconnect and destroy the stream and release loop resources on failure or close. Use `stop_device` to reset queues, or `reopen_device` after loss with a fresh inventory. Reopening increments the epoch. Late events cannot advance the new device clock. `close_device` consumes the Hirsel storage.

## Focused check

In this directory run an isolated stock PipeWire daemon in one terminal. The test configuration loads only virtual audio nodes.

```sh
mkdir -m 700 /tmp/hirsel-pipewire-law
PIPEWIRE_RUNTIME_DIR=/tmp/hirsel-pipewire-law pipewire -c "$PWD/virtual.conf"
```

In a second terminal run the grouped test.

```sh
hirsel test . --all --exact hirsel.ai/pipewire@1/tests/virtual_loopback --grant Clock --grant Net
```

Stop the daemon and remove its empty runtime directory. The test reads the real registry and defaults. It checks negotiation against fixed SPA bytes and exercises the process functions in memory against independent sample queues. It does not record a microphone or establish hardware streaming.
