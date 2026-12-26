# CoreAudio HAL for Hirsel

`hirsel.ai/coreaudio@1` is a standalone package. It depends only on the toolchain.
Its HAL negotiation, PCM queues and device lifecycle run with the included virtual
device. **Physical devices still need a Darwin runtime binding** for the calls and
callback below. No native archive, microphone access or host grant is used by the test.

## Run the virtual device

The enclosing workspace has its own member list. From this repository's root,
copy just the standalone package outside that workspace.

```sh
mkdir -p "$HOME/.cache/hirsel-scratch"
work=$(mktemp -d "$HOME/.cache/hirsel-scratch/coreaudio.XXXXXXXX")
cp -R coreaudio "$work/"
hirsel test "$work/coreaudio" --all --exact hirsel.ai/coreaudio@1/tests/hal_loopback
```

The test drives real package entry points with synthetic HAL properties and
buffer lists. Independent frame histories check the stereo output, mono return,
silence, order and all four loss counters. Ramps check rates across period
boundaries. It also exercises route loss, failed starts and disposal retries.

## Client

Pass a property reader and a control function to the device owner. This is the
playback sequence inside a function returning `Result[(), coreaudio.Error]`.

```hirsel
let mut dev = coreaudio.open_device_on(Playback, SystemDefault, 2, 8192)?
let accepted = coreaudio.push_playback(mut dev, first_block)?
coreaudio.start_device(mut dev, read, control)?
let tick = coreaudio.device_stats(dev)
```

- Enumerate with `list_playback_devices(64, read)` or `list_capture_devices(64, read)`.
  Pass `Id(clone(info.id))` for a named endpoint. A UID is stable across object ID changes.
  A missing UID yields `Missing`, including when the endpoint only supports the opposite direction.
- Push stereo interleaved Float32 LE, or use `open_device_on(Capture, take target, 1, 9600)`,
  start when capture is requested, then `pull_capture(mut dev, mut pcm)` for mono Float32 LE.
  Both client streams run at 48 kHz. A count is in frames. Only the returned prefix of a
  pull is valid. Full queues drop the new tail. Playback supplies silence when empty.
- `device_stats_into(dev, mut scratch)` writes five little-endian u64 values in 40 bytes.
  The order is playback overruns, playback underruns, capture overruns, capture underruns,
  then total callback frames at 48 kHz. One of three preallocated snapshots can be published
  while the client reads another and the current snapshot remains held.
- Call `refresh_device(mut dev, read)` on a device change or periodically off the audio thread.
  The callback can call `disconnect(mut io)` on loss. `Lost` stays latched until
  `stop_device(mut dev, control)`. Prime again and start to re-resolve the original target.
  Each start after stop has fresh queues, counters and converter state.
- Finish with `close_device(take dev, control)`. It stops a started device and destroys its
  IOProc. If destruction fails, the error returns the device for retry. Keep the native
  registration alive until destruction succeeds. A callback after owner loss stops transferring PCM.

## Darwin runtime binding still required

The rolling toolchain does not provide direct framework imports and callback
entry for this package. The following is the binding contract for 64-bit macOS.
Keep the registration in a runtime-owned resource with cleanup on task exit.

1. Implement `read(p)` with `read_property(p, call)`. For `AudioObjectGetPropertyDataSize`
   and `AudioObjectGetPropertyData`, use the three u32 address fields in selector,
   scope, element order, no qualifier, and return the resulting UInt32 byte count.
   Pass an in/out size and a writable span for data. Map nonzero OSStatus to
   `BackendError(status)`. `CFStringGetCString` writes into the supplied buffer and
   returns its Boolean as a number. `CFRelease` returns zero to the dispatcher.
   The package releases each returned name and UID reference after conversion.
2. Handle `CreateIOProcID` with `AudioDeviceCreateIOProcID(device, callback, context, &id)`.
   Retain the moved `IOProc` and `allocate_buffers(io, MAX_PERIOD)` in a stable context.
   Return the 64-bit IOProcID. `SetPropertyData` maps to `AudioObjectSetPropertyData`
   with no qualifier and the supplied bytes. The package uses this to disable every
   opposite-direction stream before starting. Map `Start`, `Stop` and `DestroyIOProcID`
   to `AudioDeviceStart`, `AudioDeviceStop` and `AudioDeviceDestroyIOProcID`.
   Return zero on success. Quiesce callbacks before releasing context.
3. Enter a preallocated, serialized Hirsel callback context on the HAL thread. The
   IOProc arguments are device ID, time, input AudioBufferList, input time, output
   AudioBufferList, output time and client context. Return OSStatus zero. Pass the
   selected list's header and descriptors (8 + 16 × count bytes) to `input_io_proc`
   or `output_io_proc`. Supply a nonallocating scoped copy by buffer index between
   the current callback's mData and the provided byte span. Never retain mData.
   The callback needs same-unit nonwaiting channel and Latest operations.
   Timing and thread scheduling on hardware remain unverified.

The negotiated virtual format must be native packed Float32 LPCM. The package
accepts one to 64 channels in interleaved or separate streams, periods up to
16,384 frames, and integral rates from 8 to 192 kHz. It uses the first stereo
pair, averages for mono and silences unused outputs. Equal rates bypass conversion.
Other rates use streaming linear interpolation with a one-source-frame playback
delay and no anti-alias filter.
