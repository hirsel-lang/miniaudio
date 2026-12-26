# CoreAudio HAL for Hirsel

`hirsel.ai/coreaudio@1` provides live HAL sessions, an injected registration owner
and a virtual device. It shares the [live adapter](live.hirsel) with the
[root package](../README.md). The Darwin System provider generates the native IOProc. The virtual IOProc
runs exclusively in Hirsel tests and simulations. Never call Hirsel or touch a
Hirsel value, loan, channel, Latest or runtime state on the HAL callback thread.

## Live output on Apple Silicon

Use Git directory `coreaudio`, dependency authority `[Foreign]` and grant
`Foreign=hirsel.ai/coreaudio@1/coreaudio/HalService`. Keep the session on one owner task.

```hirsel
let devices = coreaudio.enumerate_live(service, Playback, 64)?
let mut out = coreaudio.open_device_on(Playback, SystemDefault, 2, 8192)?
let primed = coreaudio.push_playback(mut out, first_block)?
let mut live = coreaudio.open_live(service, take out)?
let stats = coreaudio.live_stats_into(mut live, mut scratch)?
coreaudio.stop_live(mut live)?
coreaudio.close_live(take live)
```

Use a 40-byte stats buffer. Call `push_live` for playback or `pull_live` for a
separate mono capture session. On a route notification call `service_live`.
Use `reopen_live(mut live)?` to replace the registration on the selected route.
The grouped test below uses the default output and submits silence. It
requires callbacks to consume frames before and after reopening. Run from
the repository root on a Mac with a connected output.

```sh
hirsel test coreaudio --all --exact hirsel.ai/coreaudio@1/tests/live_playback --grant Clock --grant Foreign=hirsel.ai/coreaudio@1/coreaudio/HalService
```

## Run the virtual differential

```sh
hirsel test coreaudio --all --exact hirsel.ai/coreaudio@1/tests/hal_loopback
```

Independent frame histories and ramps check PCM order, silence, loss and rate
conversion across period boundaries. The same test exercises the owner API,
malformed stream usage, stale tokens, partial priming, route loss and disposal
retries. It uses no microphone, host grant or native archive. A physical output
smoke is separate.

## Owner sequence

Serialize each direction on its own owner. Property reads, setup and teardown
use `waits`. See [the executable example](owner_tests.hirsel) for the typed
callbacks and [the owner API](owner.hirsel) for full signatures.

1. Enumerate with `list_playback_devices(64, read)` or `list_capture_devices(64, read)`.
   Choose `SystemDefault` or `Id(clone(info.id))`. An absent UID yields `Missing`.
   Use `open_device_on(Playback, SystemDefault, 2, 8192)` for interleaved stereo
   or `open_device_on(Capture, take target, 1, 9600)` for mono. Both use Float32 LE
   at 48 kHz. Queue capacity is 1 through 65,536 frames.
2. Transfer the stopped device with `handover(take dev)` into `Owner[R]`.
   A full queue keeps the oldest prefix and counts the dropped tail. Playback
   accepts `push_playback` before handover and `prime_playback` afterwards.
3. `start_registered` resolves the route and passes `Setup` to `create_io`.
   It disables opposite streams, moves the primed prefix once into the new
   ring and only then issues `StartIO`. A short prime aborts setup. Its returned
   token belongs to this owner and this registration only.
4. Use `push_registered`, `pull_registered` and `registered_stats_into` with that
   token. Counts are frames. Only the returned capture prefix is valid.
   The 40-byte snapshot contains five little-endian u64 values in order, playback
   overruns, playback underruns, capture overruns, capture underruns and callback
   frames at 48 kHz. Pre-start overruns are added once to each fresh snapshot.
   Pass the raw `i32` return of `CoreAudio.pcm.stats` to `registered_stats_into`.
   Status 0 keeps the registration running. Status 1 returns the final valid
   snapshot and latches `Lost`. Negative statuses clear the buffer and return
   `BackendError(status)` (−1 disconnected, −2 invalid registration, −3 bad span).
   Unexpected positive statuses clear the buffer and return `BadProperty`.
5. Call `refresh_registration` on route changes. On loss, transfers stop. Call
   `stop_registered` before priming and starting again. `close_registered`
   consumes the owner on success. A failed stop or destroy retains the registration
   for retry and never calls release. Successful destroy precedes a single
   consuming `release_io`.

## Darwin binding

The root package uses `Foreign=hirsel.ai/miniaudio@1/miniaudio/Audio` on
`Any`. Its `RegisteredIO` resource holds the grant and registration handle,
and releases unconditionally on drop. The runtime must prevent future callback entry and drain active callbacks
before freeing storage, including on partial setup, cancellation and run end.

- `read_property` uses selector, scope and element in that order. Data is
  bounded to 16,384 bytes. The runtime clears pointer fields before returning
  stream configuration. Names and UIDs use a separate typed text resource,
  a 1,025-byte UTF-8 destination and a consuming release even on conversion failure.
- `Setup` carries device, direction (capture 0, playback 1), rate, stream widths
  and capacity. The owner checks the registration identity and the nonzero
  generation in the 12 + 4 × N byte stream-usage record. The first eight bytes
  contain the generation, followed by N and N zero flags. `create_io` takes no
  token operand. For `set_usage` the provider gets the native IOProc ID solely
  from the typed registration and overwrites the first eight bytes in aligned
  native scratch before calling HAL.
- The generated native entry owns preallocated memory and a bounded ring per
  registration. The [virtual PCM reference](pcm.hirsel) defines buffer validation,
  Float32 conversion, mono averaging, first-pair stereo, silence and accounting.
  It accepts 1–64 channels, periods through 16,384 frames and integral 8–192 kHz
  rates. Equal rates bypass conversion. Other rates use linear interpolation
  with a one-source-frame playback delay and no anti-alias filter.
